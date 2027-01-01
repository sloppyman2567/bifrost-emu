// gles.c — random OpenGL ES 3.2 calls for Scripts/Testing/gles_fuzz.py, which runs them on this machine's driver and through Bifrost on the
// same driver: every line has to be the same.
//
//   gles SEED STEPS [SKIPPED,STEPS]
//
// Each step has random numbers of its own, so leaving one out changes no other. A step prints what the calls returned, the GL error, and a hash
// of the memory or picture they changed. Everything stays within what the specification defines: what a program reads was written before, no
// vertex lies outside its buffer, and no texture is drawn to and read at once. Client memory ends right at a page that can't be read, or
// lies in a read-only, shared or split mapping, because those are what the thunk has to get right.
#define _GNU_SOURCE
#define GL_GLES_PROTOTYPES 1
#include <EGL/egl.h>
#include <GLES3/gl32.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifdef __aarch64__  // a static program has no libraries: Bifrost's own calls hand out the thunks
static uint64_t host_call(uint64_t number, uint64_t a, uint64_t b) {
    register uint64_t x0 __asm__("x0") = a, x1 __asm__("x1") = b, x8 __asm__("x8") = number;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory");
    return x0;
}
static void *open_library(const char *name) { return (void *)host_call(0x1002, (uintptr_t)name, 2); }
static void *find(void *library, const char *name) { return (void *)host_call(0x1003, (uintptr_t)library, (uintptr_t)name); }
#else
#include <dlfcn.h>
static void *open_library(const char *name) { return dlopen(name, RTLD_NOW); }
static void *find(void *library, const char *name) { return dlsym(library, name); }
#endif

#define EGL_CALLS(X) X(GetDisplay) X(Initialize) X(BindAPI) X(ChooseConfig) X(CreatePbufferSurface) X(CreateContext) X(MakeCurrent) X(GetProcAddress)
#define GL_CALLS(X) \
    X(ActiveTexture) X(AttachShader) X(BeginQuery) X(BeginTransformFeedback) X(BindBuffer) X(BindBufferBase) X(BindBufferRange) X(BindFramebuffer) \
    X(BindRenderbuffer) X(BindSampler) X(BindTexture) X(BindVertexArray) X(BlendColor) X(BlendEquationSeparate) X(BlendFuncSeparate) \
    X(BlitFramebuffer) X(BufferData) X(BufferSubData) X(CheckFramebufferStatus) X(Clear) X(ClearBufferfv) X(ClearBufferfi) X(ClearColor) \
    X(ClearDepthf) X(ClearStencil) X(ClientWaitSync) X(ColorMask) X(CompileShader) X(CopyBufferSubData) X(CopyImageSubData) \
    X(CopyTexSubImage2D) X(CreateProgram) X(CreateShader) X(CullFace) X(DeleteBuffers) X(DeleteProgram) X(DeleteShader) X(DeleteSync) \
    X(DeleteTextures) X(DepthFunc) X(DepthMask) X(DepthRangef) X(Disable) X(DisableVertexAttribArray) X(DispatchCompute) X(DrawArrays) \
    X(DrawArraysIndirect) X(DrawArraysInstanced) X(DrawElements) X(DrawElementsBaseVertex) X(DrawElementsIndirect) X(DrawElementsInstanced) \
    X(DrawRangeElements) X(Enable) X(EnableVertexAttribArray) X(EndQuery) X(EndTransformFeedback) X(FenceSync) X(Finish) \
    X(FlushMappedBufferRange) X(FramebufferRenderbuffer) X(FramebufferTexture2D) X(FrontFace) X(GenBuffers) X(GenFramebuffers) X(GenQueries) \
    X(GenRenderbuffers) X(GenSamplers) X(GenTextures) X(GenVertexArrays) X(GenerateMipmap) X(GetActiveAttrib) X(GetActiveUniform) \
    X(GetActiveUniformsiv) X(GetAttachedShaders) X(GetAttribLocation) X(GetBooleanv) X(GetBufferParameteri64v) X(GetBufferParameteriv) \
    X(GetBufferPointerv) X(GetError) X(GetFloatv) X(GetFramebufferAttachmentParameteriv) X(GetInteger64v) X(GetIntegeri_v) X(GetIntegerv) \
    X(GetInternalformativ) X(GetProgramInfoLog) X(GetProgramInterfaceiv) X(GetProgramResourceIndex) X(GetProgramResourceName) \
    X(GetProgramResourceiv) X(GetProgramiv) X(GetQueryObjectuiv) X(GetSamplerParameterfv) X(GetShaderPrecisionFormat) X(GetShaderSource) \
    X(GetShaderiv) X(GetSynciv) X(GetTexLevelParameteriv) X(GetTexParameteriv) X(GetTransformFeedbackVarying) X(GetUniformBlockIndex) \
    X(GetUniformIndices) X(GetUniformLocation) X(GetUniformfv) X(GetUniformiv) X(GetVertexAttribPointerv) X(GetVertexAttribfv) \
    X(GetVertexAttribiv) X(InvalidateFramebuffer) X(IsBuffer) X(IsEnabled) X(IsSync) X(IsTexture) X(LinkProgram) X(MapBufferRange) \
    X(MemoryBarrier) X(PixelStorei) X(PolygonOffset) X(ProgramUniform4fv) X(ReadPixels) X(RenderbufferStorageMultisample) X(SampleCoverage) \
    X(SamplerParameterf) X(SamplerParameteri) X(Scissor) X(ShaderSource) X(StencilFuncSeparate) X(StencilMaskSeparate) X(StencilOpSeparate) \
    X(TexImage2D) X(TexImage3D) X(TexParameterf) X(TexParameteri) X(TexStorage2D) X(TexStorage3D) X(TexSubImage2D) X(TexSubImage3D) \
    X(TransformFeedbackVaryings) X(Uniform1f) X(Uniform1fv) X(Uniform1i) X(Uniform1iv) X(Uniform1ui) X(Uniform2f) X(Uniform2fv) X(Uniform3f) \
    X(Uniform3fv) X(Uniform4f) X(Uniform4fv) X(Uniform4i) X(Uniform4iv) X(UniformBlockBinding) X(UniformMatrix2x3fv) X(UniformMatrix4fv) \
    X(UnmapBuffer) X(UseProgram) X(VertexAttrib4f) X(VertexAttrib4fv) X(VertexAttribDivisor) X(VertexAttribIPointer) X(VertexAttribPointer) \
    X(Viewport) X(WaitSync)
#define X(n) static __typeof__(&egl##n) egl_##n;
EGL_CALLS(X)
#undef X
#define X(n) static __typeof__(&gl##n) gl_##n;
GL_CALLS(X)
#undef X
#define GL(n) gl_##n

// ── Random numbers, output ──
// Every place in this file draws from a row of its own: in `f(below(3), below(5))` a compiler may ask for the second number first, and the
// one for AArch64 does not choose as the one for x86-64.
enum { PLACES = 1500, FIRST_PLACE = __COUNTER__ };
static uint64_t state;
static uint32_t drawn[PLACES];
static uint64_t mix(uint64_t z) {
    z = (z ^ z >> 30) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ z >> 27) * 0x94d049bb133111ebull;
    return z ^ z >> 31;
}
static void random_begin(uint64_t seed) {
    state = mix(seed);
    memset(drawn, 0, sizeof(drawn));
}
static uint64_t next_at(int place) { return mix(state + mix((uint64_t)place << 32 | ++drawn[place])); }
static int below_at(int place, int n) { return (int)(next_at(place) % (uint64_t)n); }
static int from_at(int place, int low, int high) { return low + below_at(place, high - low + 1); }
static float real_at(int place, float low, float high) { return low + (high - low) * (float)below_at(place, 4097) / 4096; }
#define PLACE (__COUNTER__ - FIRST_PLACE)
#define next() next_at(PLACE)
#define below(n) below_at(PLACE, n)
#define from(low, high) from_at(PLACE, low, high)
#define one_in(n) (below(n) == 0)
#define real(low, high) real_at(PLACE, low, high)
#define PICK(...) ((const int[]){__VA_ARGS__}[below(sizeof((const int[]){__VA_ARGS__}) / sizeof(int))])

static uint64_t hash(const void *data, size_t size) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < size; ++i) h = (h ^ ((const uint8_t *)data)[i]) * 0x100000001b3ull;
    return h;
}
static void say(const char *format, ...) {
    va_list list;
    va_start(list, format);
    putchar(' ');
    vprintf(format, list);
    va_end(list);
}
static void say_hash(const char *what, const void *data, size_t size) { say("%s=%016llx", what, (unsigned long long)hash(data, size)); }

// ── Client memory ──
struct block { uint8_t *data, *map; size_t size, mapped; };
static size_t page;
// Memory for `size` bytes that ends right before a page nothing may touch. `kind`: 0 private, 1 shared, 2 in two mappings.
static struct block block_new(size_t size, int kind) {
    const size_t room = (size + page - 1) / page * page + (size ? 0 : page);
    struct block b = {.size = size, .mapped = room + page};
    b.map = mmap(NULL, b.mapped, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (kind) {  // a file's pages, for all of it or for the last page
        const size_t start = kind == 1 ? 0 : room - page;
        const int fd = (int)syscall(SYS_memfd_create, "block", 0);
        if (ftruncate(fd, (off_t)(room - start)) || mmap(b.map + start, room - start, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) == MAP_FAILED) abort();
        close(fd);
    }
    mprotect(b.map + room, page, PROT_NONE);
    b.data = b.map + room - size;
    return b;
}
static struct block block_any(size_t size) { return block_new(size, one_in(3) ? from(1, 2) : 0); }
static void block_free(struct block *b) {
    if (b->map) munmap(b->map, b->mapped);
    *b = (struct block){0};
}
// Floats that are easy on every format, or any bytes.
static void fill(void *data, size_t size) {
    uint8_t *at = data;
    const bool floats = !one_in(4);
    for (size_t i = 0; i < size; i += 4) {
        const float f = real(-1.5f, 1.5f);
        uint32_t word = (uint32_t)next() & 0x7f7f7f7f;  // no NaN in there either, whatever it is read as
        if (floats) memcpy(&word, &f, 4);
        memcpy(at + i, &word, size - i < 4 ? size - i : 4);
    }
}
static struct block block_filled(size_t size) {
    struct block b = block_any(size);
    fill(b.data, size);
    if (one_in(3)) mprotect(b.map, b.mapped - page, PROT_READ);
    return b;
}
static struct block block_out(size_t size) {
    struct block b = block_any(size);
    memset(b.data, 0xa5, size);
    return b;
}

// ── Objects ──
enum { SIDE = 64, BUFFERS = 6, CAPTURE = BUFFERS, STORAGE, ALL_BUFFERS, TEXTURES = 6, TARGETS = 3, PROGRAMS = 4, ARRAYS = 3, ATTRIBUTES = 3, CONTEXTS = 2, SAMPLERS = 3 };
static struct buffer { GLuint name, generation; size_t size; uint8_t *map; size_t map_at, map_size; GLbitfield access; } buffers[ALL_BUFFERS];
static struct texture { GLuint name; GLenum target; int w, h, d, format, levels; bool fixed; } textures[TEXTURES];
static const GLenum kTargets[TEXTURES] = {GL_TEXTURE_2D, GL_TEXTURE_2D, GL_TEXTURE_CUBE_MAP, GL_TEXTURE_3D, GL_TEXTURE_2D_ARRAY, GL_TEXTURE_2D};
static GLuint target_textures[TARGETS], samplers[SAMPLERS], programs[PROGRAMS], compute;
struct attribute { bool on, client; int buffer, size, type, stride; GLuint generation; size_t at; struct block memory; int divisor; };
static struct context {
    EGLContext egl;
    GLuint framebuffers[TARGETS], multisampled, arrays[ARRAYS], query;
    struct attribute attributes[ARRAYS][ATTRIBUTES];
    int array, target, program;
} contexts[CONTEXTS], *now;
static int current;
static EGLDisplay display;
static EGLSurface surface;

static const struct format { GLenum internal, format, type; int bytes; bool sized, renders; } formats[] = {
    {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4, true, true}, {GL_RGB8, GL_RGB, GL_UNSIGNED_BYTE, 3, true, true},
    {GL_RG8, GL_RG, GL_UNSIGNED_BYTE, 2, true, true}, {GL_R8, GL_RED, GL_UNSIGNED_BYTE, 1, true, true},
    {GL_RGB565, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, 2, true, true}, {GL_RGBA4, GL_RGBA, GL_UNSIGNED_SHORT_4_4_4_4, 2, true, true},
    {GL_RGB5_A1, GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1, 2, true, true}, {GL_RGB10_A2, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV, 4, true, true},
    {GL_SRGB8_ALPHA8, GL_RGBA, GL_UNSIGNED_BYTE, 4, true, true}, {GL_RGBA8_SNORM, GL_RGBA, GL_BYTE, 4, true, false},
    {GL_RGBA16F, GL_RGBA, GL_FLOAT, 16, true, false}, {GL_RGB9_E5, GL_RGB, GL_UNSIGNED_INT_5_9_9_9_REV, 4, true, false},
    {GL_RGBA, GL_RGBA, GL_UNSIGNED_BYTE, 4, false, true}, {GL_LUMINANCE, GL_LUMINANCE, GL_UNSIGNED_BYTE, 1, false, false},
    {GL_LUMINANCE_ALPHA, GL_LUMINANCE_ALPHA, GL_UNSIGNED_BYTE, 2, false, false}, {GL_ALPHA, GL_ALPHA, GL_UNSIGNED_BYTE, 1, false, false}};
enum { FORMATS = sizeof(formats) / sizeof(formats[0]) };

// ── Pixel memory ──
struct pixels { int alignment, row_length, image_height, skip_pixels, skip_rows, skip_images; size_t size; };
// A random layout for w x h x d pixels and the bytes it covers, to the last one the specification reads.
static struct pixels layout(int w, int h, int d, int bytes, bool images) {
    struct pixels p = {.alignment = PICK(1, 2, 4, 4, 8)};
    if (one_in(3)) { p.row_length = w + below(9); p.skip_pixels = below(p.row_length - w + 1); }
    if (one_in(4)) p.skip_rows = below(4);
    if (images && one_in(3)) { p.image_height = h + below(4); p.skip_images = below(3); }
    const size_t row = (((size_t)(p.row_length ? p.row_length : w) * bytes) + p.alignment - 1) / p.alignment * p.alignment;
    const size_t image = row * (size_t)(p.image_height ? p.image_height : h);
    p.size = image * (p.skip_images + d - 1) + row * (p.skip_rows + h - 1) + (size_t)(p.skip_pixels + w) * bytes;
    return p;
}
static void unpack(const struct pixels *p) {
    static const struct pixels plain = {.alignment = 4};
    if (!p) p = &plain;
    GL(PixelStorei)(GL_UNPACK_ALIGNMENT, p->alignment);
    GL(PixelStorei)(GL_UNPACK_ROW_LENGTH, p->row_length);
    GL(PixelStorei)(GL_UNPACK_IMAGE_HEIGHT, p->image_height);
    GL(PixelStorei)(GL_UNPACK_SKIP_PIXELS, p->skip_pixels);
    GL(PixelStorei)(GL_UNPACK_SKIP_ROWS, p->skip_rows);
    GL(PixelStorei)(GL_UNPACK_SKIP_IMAGES, p->skip_images);
}
static void pack(const struct pixels *p) {
    static const struct pixels plain = {.alignment = 4};
    if (!p) p = &plain;
    GL(PixelStorei)(GL_PACK_ALIGNMENT, p->alignment);
    GL(PixelStorei)(GL_PACK_ROW_LENGTH, p->row_length);
    GL(PixelStorei)(GL_PACK_SKIP_PIXELS, p->skip_pixels);
    GL(PixelStorei)(GL_PACK_SKIP_ROWS, p->skip_rows);
}
static void bind_target(void) { GL(BindFramebuffer)(GL_FRAMEBUFFER, now->framebuffers[now->target]); }
static void picture(void) {
    static uint8_t data[SIDE * SIDE * 4];
    GL(ReadPixels)(0, 0, SIDE, SIDE, GL_RGBA, GL_UNSIGNED_BYTE, data);
    say_hash("picture", data, sizeof(data));
}

// ── Buffers ──
static int buffer_with(size_t size) {  // one that holds `size` bytes and is not mapped, or -1
    const int first = below(BUFFERS);
    for (int i = 0; i < BUFFERS; ++i) {
        const int b = (first + i) % BUFFERS;
        if (buffers[b].size >= size && !buffers[b].map) return b;
    }
    return -1;
}
static void buffer_new(int b, size_t size) {
    struct buffer *o = &buffers[b];
    if (!o->name) { GL(GenBuffers)(1, &o->name); ++o->generation; }
    struct block data = block_filled(size);
    GL(BindBuffer)(GL_COPY_WRITE_BUFFER, o->name);
    // New storage ends a mapping, but Mesa 26.3 then writes what was mapped for reading and writing over the new contents.
    if (o->map && (o->access & GL_MAP_READ_BIT) && (o->access & GL_MAP_WRITE_BIT)) GL(UnmapBuffer)(GL_COPY_WRITE_BUFFER);
    GL(BufferData)(GL_COPY_WRITE_BUFFER, (GLsizeiptr)size, data.data, (GLenum)PICK(GL_STATIC_DRAW, GL_DYNAMIC_DRAW, GL_STREAM_READ, GL_DYNAMIC_COPY));
    block_free(&data);
    o->size = size;
    o->map = NULL;
}
static void buffer_hash(int b) {
    struct buffer *o = &buffers[b];
    if (o->map || !o->size) return;
    GL(BindBuffer)(GL_COPY_READ_BUFFER, o->name);
    const void *data = GL(MapBufferRange)(GL_COPY_READ_BUFFER, 0, (GLsizeiptr)o->size, GL_MAP_READ_BIT);
    if (data) say_hash("buffer", data, o->size);
    else say("unmappable");
    say("unmap=%d", GL(UnmapBuffer)(GL_COPY_READ_BUFFER));
}
static void step_buffer_data(void) {
    const int b = below(BUFFERS);
    if (one_in(5)) {  // a new name; what other programs state holds of the old one stays alive in the driver
        GL(DeleteBuffers)(1, &buffers[b].name);
        buffers[b] = (struct buffer){.generation = buffers[b].generation};
    }
    buffer_new(b, (size_t)PICK(64, 100, 1024, 4096, 4097, 20000, 70000));
    say("data b%d %zu is=%d", b, buffers[b].size, GL(IsBuffer)(buffers[b].name));
    buffer_hash(b);
}
static void step_buffer_sub_data(void) {
    const int b = below(BUFFERS);
    const size_t at = (size_t)below((int)buffers[b].size), size = (size_t)from(1, (int)(buffers[b].size - at));
    // Beside a mapped range this is allowed, but Mesa 26.3 then loses what is written to the mapping (Dispatch.cpp, Remap).
    if (buffers[b].map && (at >= buffers[b].map_at + buffers[b].map_size || at + size <= buffers[b].map_at)) { say("beside the map"); return; }
    struct block data = block_filled(size);
    GL(BindBuffer)(GL_COPY_WRITE_BUFFER, buffers[b].name);
    GL(BufferSubData)(GL_COPY_WRITE_BUFFER, (GLintptr)at, (GLsizeiptr)size, data.data);
    block_free(&data);
    say("sub b%d %zu+%zu", b, at, size);
    buffer_hash(b);
}
static void step_buffer_copy(void) {
    const int a = below(BUFFERS), b = below(BUFFERS);
    const size_t least = buffers[a].size < buffers[b].size ? buffers[a].size : buffers[b].size, size = (size_t)from(1, (int)least / 2);
    const size_t at = a == b ? 0 : (size_t)below((int)(buffers[a].size - size + 1)), to = a == b ? least / 2 : (size_t)below((int)(buffers[b].size - size + 1));
    GL(BindBuffer)(GL_COPY_READ_BUFFER, buffers[a].name);
    GL(BindBuffer)(GL_COPY_WRITE_BUFFER, buffers[b].name);
    GL(CopyBufferSubData)(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, (GLintptr)at, (GLintptr)to, (GLsizeiptr)size);
    say("copy b%d+%zu b%d+%zu %zu", a, at, b, to, size);
    buffer_hash(b);
}
static void step_buffer_map(void) {
    const int b = below(BUFFERS);
    struct buffer *o = &buffers[b];
    if (o->map || one_in(12)) {  // what the driver has to refuse: mapped already, nothing bound, no bytes, reading what is thrown away
        const int wrong = o->map ? 0 : from(1, 3);
        GL(BindBuffer)(GL_COPY_READ_BUFFER, wrong == 1 ? 0 : o->name);
        const void *got = GL(MapBufferRange)(GL_COPY_READ_BUFFER, 0, wrong == 2 ? 0 : 16, GL_MAP_READ_BIT | (wrong == 3 ? GL_MAP_INVALIDATE_RANGE_BIT : 0));
        say("map refused b%d %d %s", b, wrong, got ? "NOT" : "NULL");
        return;
    }
    o->map_at = one_in(2) ? 0 : (size_t)below((int)o->size);
    o->map_size = one_in(2) ? o->size - o->map_at : (size_t)from(1, (int)(o->size - o->map_at));
    o->access = (GLbitfield)PICK(GL_MAP_READ_BIT, GL_MAP_WRITE_BIT, GL_MAP_WRITE_BIT, GL_MAP_READ_BIT | GL_MAP_WRITE_BIT, GL_MAP_WRITE_BIT | GL_MAP_FLUSH_EXPLICIT_BIT,
                                 GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_RANGE_BIT, GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT);
    if (o->access & GL_MAP_INVALIDATE_BUFFER_BIT) { o->map_at = 0; o->map_size = o->size; }
    const GLenum target = (GLenum)PICK(GL_COPY_WRITE_BUFFER, GL_ARRAY_BUFFER, GL_PIXEL_PACK_BUFFER);
    GL(BindBuffer)(target, o->name);
    o->map = GL(MapBufferRange)(target, (GLintptr)o->map_at, (GLsizeiptr)o->map_size, o->access);
    say("map b%d %zu+%zu access=%x %s", b, o->map_at, o->map_size, o->access, o->map ? "yes" : "NULL");
    if (!o->map) { GL(BindBuffer)(target, 0); return; }
    if (o->access & GL_MAP_READ_BIT) say_hash("read", o->map, o->map_size);
    void *pointer = NULL;
    GLint64 length = -1;
    GL(GetBufferPointerv)(target, GL_BUFFER_MAP_POINTER, &pointer);
    GL(GetBufferParameteri64v)(target, GL_BUFFER_MAP_LENGTH, &length);
    say("same=%d length=%lld", pointer == o->map, (long long)length);
    if (o->access & GL_MAP_WRITE_BIT) {
        const bool whole = o->access & (GL_MAP_INVALIDATE_RANGE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT);
        const size_t at = whole ? 0 : (size_t)below((int)o->map_size), size = whole ? o->map_size : (size_t)from(1, (int)(o->map_size - at));
        fill(o->map + at, size);
        if (o->access & GL_MAP_FLUSH_EXPLICIT_BIT) GL(FlushMappedBufferRange)(target, (GLintptr)at, (GLsizeiptr)size);
        say("write %zu+%zu", at, size);
    }
    if (target != GL_COPY_WRITE_BUFFER) GL(BindBuffer)(target, 0);
    if (one_in(4)) return;  // it stays mapped while other steps run
    GL(BindBuffer)(GL_COPY_WRITE_BUFFER, o->name);
    say("unmap=%d", GL(UnmapBuffer)(GL_COPY_WRITE_BUFFER));
    o->map = NULL;
    buffer_hash(b);
}
static void step_buffer_unmap(void) {
    for (int b = 0; b < BUFFERS; ++b) {
        struct buffer *o = &buffers[b];
        if (!o->map) continue;
        if (o->access & GL_MAP_READ_BIT) say_hash("read", o->map, o->map_size);
        GL(BindBuffer)(GL_COPY_WRITE_BUFFER, o->name);
        say("unmap b%d=%d", b, GL(UnmapBuffer)(GL_COPY_WRITE_BUFFER));
        o->map = NULL;
        buffer_hash(b);
    }
}

// ── Textures ──
static void texture_upload(int t, int level, int face, int x, int y, int z, int w, int h, int d, bool whole) {
    const struct texture *o = &textures[t];
    const struct format *f = &formats[o->format];
    const bool deep = o->target == GL_TEXTURE_3D || o->target == GL_TEXTURE_2D_ARRAY;
    const struct pixels p = layout(w, h, d, f->bytes, deep);
    const int b = one_in(3) ? buffer_with(p.size + 64) : -1;  // from a pixel buffer, at an offset its type allows
    const size_t at = b < 0 ? 0 : (size_t)below((int)(buffers[b].size - p.size) / 16 + 1) * 16;
    struct block data = {0};
    if (b < 0) data = block_filled(p.size);
    const void *from_where = b < 0 ? (const void *)data.data : (const void *)at;
    unpack(&p);
    if (b >= 0) GL(BindBuffer)(GL_PIXEL_UNPACK_BUFFER, buffers[b].name);
    const GLenum target = o->target == GL_TEXTURE_CUBE_MAP ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + (GLenum)face : o->target;
    if (deep && whole) GL(TexImage3D)(target, level, (GLint)f->internal, w, h, d, 0, f->format, f->type, from_where);
    else if (deep) GL(TexSubImage3D)(target, level, x, y, z, w, h, d, f->format, f->type, from_where);
    else if (whole) GL(TexImage2D)(target, level, (GLint)f->internal, w, h, 0, f->format, f->type, from_where);
    else GL(TexSubImage2D)(target, level, x, y, w, h, f->format, f->type, from_where);
    GL(BindBuffer)(GL_PIXEL_UNPACK_BUFFER, 0);
    unpack(NULL);
    block_free(&data);
    if (b >= 0) say("from b%d+%zu", b, at);
}
static void texture_new(int t) {
    struct texture *o = &textures[t];
    if (o->name) GL(DeleteTextures)(1, &o->name);
    *o = (struct texture){.target = kTargets[t], .w = PICK(1, 3, 8, 16, 31, 64), .h = PICK(1, 5, 8, 16, 33, 64), .d = 1, .levels = 1, .format = below(FORMATS)};
    if (o->target == GL_TEXTURE_CUBE_MAP) o->h = o->w;
    if (o->target == GL_TEXTURE_3D || o->target == GL_TEXTURE_2D_ARRAY) o->d = from(1, 5);
    o->fixed = formats[o->format].sized && one_in(2);
    GL(GenTextures)(1, &o->name);
    GL(ActiveTexture)(GL_TEXTURE0 + (GLenum)t);
    GL(BindTexture)(o->target, o->name);
    const bool deep = o->d > 1 || o->target == GL_TEXTURE_3D || o->target == GL_TEXTURE_2D_ARRAY;
    if (o->fixed && deep) GL(TexStorage3D)(o->target, 1, formats[o->format].internal, o->w, o->h, o->d);
    else if (o->fixed) GL(TexStorage2D)(o->target, 1, formats[o->format].internal, o->w, o->h);
    for (int face = 0; face < (o->target == GL_TEXTURE_CUBE_MAP ? 6 : 1); ++face) texture_upload(t, 0, face, 0, 0, 0, o->w, o->h, o->d, !o->fixed);
    GL(TexParameteri)(o->target, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    GL(TexParameteri)(o->target, GL_TEXTURE_MAG_FILTER, PICK(GL_NEAREST, GL_LINEAR));
    say("texture t%d %dx%dx%d format=%x%s is=%d", t, o->w, o->h, o->d, formats[o->format].internal, o->fixed ? " storage" : "", GL(IsTexture)(o->name));
}
// What a texture of a format that can be drawn to holds.
static void texture_hash(int t, int z) {
    const struct texture *o = &textures[t];
    if (!formats[o->format].renders || (o->target != GL_TEXTURE_2D && o->target != GL_TEXTURE_CUBE_MAP)) return;
    static GLuint framebuffers[CONTEXTS];
    if (!framebuffers[current]) GL(GenFramebuffers)(1, &framebuffers[current]);
    GL(BindFramebuffer)(GL_FRAMEBUFFER, framebuffers[current]);
    GL(FramebufferTexture2D)(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, o->target == GL_TEXTURE_2D ? o->target : GL_TEXTURE_CUBE_MAP_POSITIVE_X + (GLenum)z, o->name, 0);
    if (GL(CheckFramebufferStatus)(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE && formats[o->format].internal != GL_RGB10_A2) {
        struct block data = block_out((size_t)(o->w * o->h * 4));
        GL(ReadPixels)(0, 0, o->w, o->h, GL_RGBA, GL_UNSIGNED_BYTE, data.data);
        say_hash("texels", data.data, data.size);
        block_free(&data);
    }
    GL(FramebufferTexture2D)(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    bind_target();
}
static void step_texture_new(void) {
    const int t = below(TEXTURES);
    texture_new(t);
    texture_hash(t, below(6));
}
static void step_texture_sub(void) {
    const int t = below(TEXTURES), face = below(6);
    struct texture *o = &textures[t];
    const int w = from(1, o->w), h = from(1, o->h), d = from(1, o->d), x = below(o->w - w + 1), y = below(o->h - h + 1), z = below(o->d - d + 1);
    GL(ActiveTexture)(GL_TEXTURE0 + (GLenum)t);
    say("sub t%d %d,%d,%d %dx%dx%d", t, x, y, z, w, h, d);
    texture_upload(t, 0, o->target == GL_TEXTURE_CUBE_MAP ? face : 0, x, y, z, w, h, d, false);
    texture_hash(t, face);
}
static void step_texture_copy(void) {
    const int t = PICK(0, 1, 5);
    struct texture *o = &textures[t];
    const int w = from(1, o->w), h = from(1, o->h), x = below(o->w - w + 1), y = below(o->h - h + 1);
    GL(ActiveTexture)(GL_TEXTURE0 + (GLenum)t);
    GL(CopyTexSubImage2D)(GL_TEXTURE_2D, 0, x, y, below(SIDE - w + 1), below(SIDE - h + 1), w, h);
    say("copy to t%d %d,%d %dx%d", t, x, y, w, h);
    texture_hash(t, 0);
}
static void step_texture_image_copy(void) {  // between two textures of the same format
    int a = 0, b = 1;
    for (int i = 0; i < 20; ++i) {
        a = PICK(0, 1, 5); b = PICK(0, 1, 5);
        if (a != b && textures[a].format == textures[b].format) break;
    }
    const int w = textures[a].w < textures[b].w ? textures[a].w : textures[b].w, h = textures[a].h < textures[b].h ? textures[a].h : textures[b].h;
    if (a == b) return;
    GL(CopyImageSubData)(textures[a].name, GL_TEXTURE_2D, 0, 0, 0, 0, textures[b].name, GL_TEXTURE_2D, 0, 0, 0, 0, w, h, 1);
    say("image copy t%d t%d %dx%d", a, b, w, h);
    texture_hash(b, 0);
}
static void step_texture_parameters(void) {
    const int t = below(TEXTURES);
    struct texture *o = &textures[t];
    GL(ActiveTexture)(GL_TEXTURE0 + (GLenum)t);
    if (one_in(3) && !o->fixed) {
        GL(GenerateMipmap)(o->target);
        say("mipmap t%d", t);
    }
    const GLenum names[] = {GL_TEXTURE_WRAP_S, GL_TEXTURE_WRAP_T, GL_TEXTURE_WRAP_R, GL_TEXTURE_SWIZZLE_R, GL_TEXTURE_SWIZZLE_A, GL_TEXTURE_MAG_FILTER, GL_TEXTURE_BASE_LEVEL};
    const int n = below(7);
    const int value = n < 3 ? PICK(GL_REPEAT, GL_CLAMP_TO_EDGE, GL_MIRRORED_REPEAT) : n < 5 ? PICK(GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA, GL_ZERO, GL_ONE)
                    : n == 5 ? PICK(GL_NEAREST, GL_LINEAR, GL_RGBA) : 0;
    if (one_in(2)) GL(TexParameteri)(o->target, names[n], value);
    else GL(TexParameterf)(o->target, names[n], (GLfloat)value);
    GLint got[4] = {-1, -1, -1, -1}, size[2] = {-1, -1};
    GL(GetTexParameteriv)(o->target, names[n], got);
    if (o->target == GL_TEXTURE_2D) { GL(GetTexLevelParameteriv)(o->target, 0, GL_TEXTURE_WIDTH, size); GL(GetTexLevelParameteriv)(o->target, 0, GL_TEXTURE_INTERNAL_FORMAT, size + 1); }
    say("parameter t%d %x=%x got=%x size=%d format=%x", t, names[n], value, got[0], size[0], size[1]);
}
static void step_sampler(void) {
    const int s = below(SAMPLERS), unit = below(TEXTURES);
    GL(SamplerParameteri)(samplers[s], GL_TEXTURE_MIN_FILTER, PICK(GL_NEAREST, GL_LINEAR));
    GL(SamplerParameteri)(samplers[s], GL_TEXTURE_WRAP_S, PICK(GL_REPEAT, GL_CLAMP_TO_EDGE, GL_MIRRORED_REPEAT, GL_CLAMP_TO_BORDER));
    GL(SamplerParameterf)(samplers[s], GL_TEXTURE_MAX_LOD, real(0, 4));
    GLfloat lod = -1;
    GL(GetSamplerParameterfv)(samplers[s], GL_TEXTURE_MAX_LOD, &lod);
    const bool on = !one_in(3);
    GL(BindSampler)((GLuint)unit, on ? samplers[s] : 0);
    say("sampler s%d unit=%d on=%d lod=%a", s, unit, on, lod);
}

// ── Programs ──
static char text[16384];
static size_t text_size;
static void put(const char *format, ...) {
    va_list list;
    va_start(list, format);
    text_size += (size_t)vsnprintf(text + text_size, sizeof(text) - text_size, format, list);
    va_end(list);
}
static void expression(int depth) {
    if (!depth || one_in(6)) {
        switch (below(11)) {
            case 0: put("c"); return;
            case 1: put("v[%d]", below(4)); return;
            case 2: put("b[%d]", below(4)); return;
            case 3: put("vec4(s,s2,s3)*0.25"); return;
            case 4: put("texture(t%d,c.xy)", PICK(0, 1, 5)); return;
            case 5: put("texture(t2,c.xyz+vec3(0.01))"); return;
            case 6: put("texture(t3,c.%s)", one_in(2) ? "xyz" : "wzy"); return;
            case 7: put("texture(t4,vec3(c.xy,float(k&3)))"); return;
            case 8: put("vec4(ivec4(k,k2.xyz)&ivec4(7))*0.1"); return;
            case 9: put("gl_FragCoord*0.015"); return;
            default: put("vec4(%.3f,%.3f,%.3f,%.3f)", real(-1, 1), real(-1, 1), real(-1, 1), real(0, 1)); return;
        }
    }
    static const char *const shapes[] = {"(%+%)", "(%-%)", "(%*%)", "mix(%,%,0.25)", "abs(%)", "fract(%)", "clamp(%,0.0,1.0)", "max(%,%)", "vec4(dot(%,%))", "(%).wzyx", "(m*%)", "sin(%)"};
    for (const char *at = shapes[below(12)]; *at; ++at) {
        if (*at == '%') expression(depth - 1);
        else put("%c", *at);
    }
}
static const char kUniforms[] =
    "precision highp float; precision highp int; precision highp sampler3D; precision highp sampler2DArray;\n"
    "uniform vec4 v[4]; uniform mat4 m; uniform mat2x3 m2; uniform float s; uniform vec2 s2; uniform vec3 s3; uniform int k; uniform ivec4 k2; uniform uint u;\n"
    "layout(std140) uniform Block { vec4 b[4]; };\n";
static GLuint shader(GLenum kind, const char *version, const char *body) {
    // In pieces, some with a length and some up to their zero, as apps do it.
    const GLuint name = GL(CreateShader)(kind);
    const int half = (int)strlen(body) / 2;
    const char *pieces[] = {version, kUniforms, body, body + half};
    const GLint lengths[] = {-1, (GLint)strlen(kUniforms), half, one_in(2) ? -1 : (GLint)strlen(body + half)};
    const char *whole[] = {version, kUniforms, body};
    if (one_in(2)) GL(ShaderSource)(name, 4, pieces, lengths);
    else GL(ShaderSource)(name, 3, whole, NULL);
    GL(CompileShader)(name);
    GLint ok = -1, length = -1;
    GL(GetShaderiv)(name, GL_COMPILE_STATUS, &ok);
    GL(GetShaderiv)(name, GL_SHADER_SOURCE_LENGTH, &length);
    struct block source = block_out((size_t)(length > 0 ? length : 1));
    GLsizei got = -1;
    GL(GetShaderSource)(name, length, &got, (char *)source.data);
    say("compiled=%d length=%d/%d", ok, length, got);
    say_hash("source", source.data, source.size);
    block_free(&source);
    return name;
}
static void program_new(int p) {
    if (programs[p]) GL(DeleteProgram)(programs[p]);
    programs[p] = GL(CreateProgram)();
    const char *version = one_in(2) ? "#version 300 es\n" : "#version 310 es\n";
    const GLuint vertex = shader(GL_VERTEX_SHADER, version,
        "layout(location=0) in vec4 a0; layout(location=1) in vec4 a1; layout(location=2) in vec4 a2; out vec4 c; out vec2 e;\n"
        "void main() { c = a1 * 0.5 + a2 * 0.5 + b[1] * 0.1; e = (m2 * s2).xy + float(u & 15u); gl_PointSize = 3.0; gl_Position = vec4((m * vec4(a0.xyz, 1.0)).xyz * 0.9, 1.0) + vec4(float(gl_InstanceID) * 0.1, 0, 0, 0); }\n");
    text_size = 0;
    put("uniform sampler2D t0; uniform sampler2D t1; uniform samplerCube t2; uniform sampler3D t3; uniform sampler2DArray t4; uniform sampler2D t5;\nin vec4 c; in vec2 e; out vec4 color;\nvoid main() { color = ");
    expression(from(1, 5));
    put(" + vec4(e * 0.01, 0, 0); }\n");
    const GLuint fragment = shader(GL_FRAGMENT_SHADER, version, text);
    GL(AttachShader)(programs[p], vertex);
    GL(AttachShader)(programs[p], fragment);
    static const char *const varyings[] = {"c", "e"};
    GL(TransformFeedbackVaryings)(programs[p], 2, varyings, GL_INTERLEAVED_ATTRIBS);
    GL(LinkProgram)(programs[p]);
    GLint ok = -1;
    GL(GetProgramiv)(programs[p], GL_LINK_STATUS, &ok);
    GLuint attached[4] = {0};
    GLsizei count = -1;
    GL(GetAttachedShaders)(programs[p], 4, &count, attached);
    say("linked=%d shaders=%d", ok, count);
    GL(DeleteShader)(vertex);
    GL(DeleteShader)(fragment);
    GL(UseProgram)(programs[p]);
    now->program = p;
    for (int t = 0; t < TEXTURES; ++t) {
        const char name[] = {'t', (char)('0' + t), 0};
        GL(Uniform1i)(GL(GetUniformLocation)(programs[p], name), t);
    }
    const GLuint block = GL(GetUniformBlockIndex)(programs[p], "Block");
    if (block != GL_INVALID_INDEX) GL(UniformBlockBinding)(programs[p], block, 0);
    GLfloat matrix[16] = {0};
    for (int i = 0; i < 4; ++i) matrix[i * 5] = 1;
    GL(UniformMatrix4fv)(GL(GetUniformLocation)(programs[p], "m"), 1, GL_FALSE, matrix);
}
static void step_program_new(void) {
    const int p = below(PROGRAMS);
    say("program p%d", p);
    program_new(p);
}
static void step_program_use(void) {
    if (one_in(4)) {  // a program in use stays so after its name was deleted, until another one or none is used
        GL(DeleteProgram)(programs[now->program]);
        GLint used = -1, left = -1;
        GL(GetIntegerv)(GL_CURRENT_PROGRAM, &used);
        GL(UseProgram)(0);
        GL(GetIntegerv)(GL_CURRENT_PROGRAM, &left);
        say("deleted p%d used=%d then=%d", now->program, used == (GLint)programs[now->program], left);
        programs[now->program] = 0;
        program_new(now->program);
        return;
    }
    now->program = below(PROGRAMS);
    GL(UseProgram)(programs[now->program]);
    say("use p%d", now->program);
}
static void step_uniform(void) {
    static const char *const names[] = {"v[0]", "v[2]", "v", "m", "m2", "s", "s2", "s3", "k", "k2", "u"};
    const int n = below(11), call = one_in(20) ? below(11) : n;  // now and then the wrong call for it
    const GLint at = GL(GetUniformLocation)(programs[now->program], names[n]);
    struct block data = block_filled(64);
    const GLfloat *f = (const GLfloat *)data.data;
    const GLint *i = (const GLint *)data.data;
    const bool one = one_in(2);
    switch (call) {
        case 0: if (one) GL(Uniform4f)(at, real(-1, 1), real(-1, 1), real(-1, 1), real(-1, 1)); else GL(Uniform4fv)(at, 1, f + 12); break;
        case 1: GL(Uniform4fv)(at, 2, f + 8); break;
        case 2: if (one) GL(ProgramUniform4fv)(programs[now->program], at, 4, f); else GL(Uniform4fv)(at, 4, f); break;
        case 3: GL(UniformMatrix4fv)(at, 1, one ? GL_TRUE : GL_FALSE, f); break;
        case 4: GL(UniformMatrix2x3fv)(at, 1, one ? GL_TRUE : GL_FALSE, f + 10); break;
        case 5: if (one) GL(Uniform1f)(at, real(-2, 2)); else GL(Uniform1fv)(at, 1, f + 15); break;
        case 6: if (one) GL(Uniform2f)(at, real(-2, 2), real(-2, 2)); else GL(Uniform2fv)(at, 1, f + 14); break;
        case 7: if (one) GL(Uniform3f)(at, real(-2, 2), real(-2, 2), real(-2, 2)); else GL(Uniform3fv)(at, 1, f + 13); break;
        case 8: if (one) GL(Uniform1i)(at, below(100)); else GL(Uniform1iv)(at, 1, i + 15); break;
        case 9: if (one) GL(Uniform4i)(at, below(9), -below(9), below(9), below(9)); else GL(Uniform4iv)(at, 1, i + 12); break;
        default: GL(Uniform1ui)(at, (GLuint)next()); break;
    }
    block_free(&data);
    say("uniform p%d %s call=%d there=%d", now->program, names[n], call, at >= 0);
    if (at < 0) return;
    const bool ints = n >= 8;
    struct block out = block_out(n == 3 ? 64 : n == 4 ? 24 : n < 3 || n == 9 ? 16 : n == 6 ? 8 : n == 7 ? 12 : 4);
    if (ints) GL(GetUniformiv)(programs[now->program], at, (GLint *)out.data);
    else GL(GetUniformfv)(programs[now->program], at, (GLfloat *)out.data);
    say_hash("value", out.data, out.size);
    block_free(&out);
}
static void step_program_questions(void) {
    const GLuint p = programs[now->program];
    GLint count = -1, active = -1, longest = -1;
    GL(GetProgramiv)(p, GL_ACTIVE_UNIFORMS, &active);
    GL(GetProgramInterfaceiv)(p, GL_UNIFORM, GL_MAX_NAME_LENGTH, &longest);
    GL(GetProgramInterfaceiv)(p, GL_UNIFORM, GL_ACTIVE_RESOURCES, &count);
    say("questions p%d active=%d/%d", now->program, active, count);
    if (active <= 0) return;
    const GLuint index = (GLuint)below(active);
    const GLsizei room = one_in(2) ? longest : from(1, 4);
    struct block name = block_out((size_t)room);
    GLsizei length = -1;
    GLint size = -1;
    GLenum type = 0;
    GL(GetActiveUniform)(p, index, room, &length, &size, &type, (char *)name.data);
    say("uniform %u %.*s size=%d type=%x", index, length, (char *)name.data, size, type);
    say_hash("name", name.data, name.size);
    length = -1;
    GL(GetProgramResourceName)(p, GL_UNIFORM, index, room, &length, (char *)name.data);
    say("resource %.*s", length, (char *)name.data);
    block_free(&name);
    const GLenum wanted[] = {GL_TYPE, GL_ARRAY_SIZE, GL_BLOCK_INDEX, GL_OFFSET, GL_MATRIX_STRIDE};
    struct block answers = block_out(5 * sizeof(GLint));
    GL(GetProgramResourceiv)(p, GL_UNIFORM, index, 5, wanted, 5, &length, (GLint *)answers.data);
    say_hash("properties", answers.data, answers.size);
    static const char *const asked[] = {"v", "s2", "not there", "b"};
    GLuint *found = (GLuint *)answers.data;
    GL(GetUniformIndices)(p, 4, asked, found);
    say("indices=%u,%u,%u,%u", found[0], found[1], found[2], found[3]);
    GLint types[2] = {-1, -1};
    const GLuint two[] = {0, (GLuint)(active - 1)};
    GL(GetActiveUniformsiv)(p, 2, two, GL_UNIFORM_TYPE, types);
    block_free(&answers);
    char attribute[32] = {0}, varying[32] = {0};
    GL(GetActiveAttrib)(p, 0, sizeof(attribute), &length, &size, &type, attribute);
    GL(GetTransformFeedbackVarying)(p, 0, sizeof(varying), NULL, &size, &type, varying);
    say("types=%x,%x attribute=%s@%d varying=%s:%x index=%u", types[0], types[1], attribute, GL(GetAttribLocation)(p, attribute), varying, type,
        GL(GetProgramResourceIndex)(p, GL_PROGRAM_OUTPUT, "color"));
}

// ── Vertices ──
static const struct { GLenum type; int bytes; bool packed; } types[] = {{GL_FLOAT, 4, false}, {GL_FLOAT, 4, false}, {GL_FLOAT, 4, false}, {GL_BYTE, 1, false}, {GL_UNSIGNED_BYTE, 1, false},
    {GL_SHORT, 2, false}, {GL_UNSIGNED_SHORT, 2, false}, {GL_HALF_FLOAT, 2, false}, {GL_FIXED, 4, false}, {GL_INT_2_10_10_10_REV, 4, true}};
static size_t element(const struct attribute *a) { return (size_t)(types[a->type].packed ? 4 : types[a->type].bytes * a->size); }
static void step_attribute(void) {
    const int index = below(ATTRIBUTES);
    struct attribute *a = &now->attributes[now->array][index];
    block_free(&a->memory);
    *a = (struct attribute){.on = true, .type = below(10), .divisor = a->divisor};
    a->size = types[a->type].packed ? 4 : from(1, 4);
    const int unit = types[a->type].bytes, natural = (int)element(a);
    a->stride = one_in(3) ? 0 : (natural + below(20) + unit - 1) / unit * unit;
    a->client = now->array == 0 && one_in(2);
    GL(BindVertexArray)(now->arrays[now->array]);
    const void *pointer;
    if (a->client) {
        const int vertices = from(3, 200);
        a->memory = block_filled((size_t)(vertices - 1) * (size_t)(a->stride ? a->stride : natural) + (size_t)natural);
        pointer = a->memory.data;
        // GL wants nothing of a client pointer's alignment, the program's own fill does not either.
        GL(BindBuffer)(GL_ARRAY_BUFFER, 0);
    } else {
        a->buffer = below(BUFFERS);
        a->generation = buffers[a->buffer].generation;
        a->at = (size_t)(below(16) * unit);
        pointer = (const void *)a->at;
        GL(BindBuffer)(GL_ARRAY_BUFFER, buffers[a->buffer].name);
    }
    const bool normalized = one_in(2);
    GL(VertexAttribPointer)((GLuint)index, a->size, types[a->type].type, normalized, a->stride, pointer);
    GL(EnableVertexAttribArray)((GLuint)index);
    GL(BindBuffer)(GL_ARRAY_BUFFER, 0);
    void *back = NULL;
    GLint got[4] = {-1, -1, -1, -1};
    GL(GetVertexAttribPointerv)((GLuint)index, GL_VERTEX_ATTRIB_ARRAY_POINTER, &back);
    GL(GetVertexAttribiv)((GLuint)index, GL_VERTEX_ATTRIB_ARRAY_STRIDE, got);
    say("attribute %d array=%d %s type=%x size=%d stride=%d/%d normal=%d pointer=%s", index, now->array, a->client ? "client" : "buffer", types[a->type].type, a->size, a->stride, got[0],
        normalized, back == pointer ? "same" : "OTHER");
}
static void step_attribute_other(void) {
    const int index = below(ATTRIBUTES);
    struct attribute *a = &now->attributes[now->array][index];
    switch (below(4)) {
        case 0:
            a->on = false;
            GL(DisableVertexAttribArray)((GLuint)index);
            say("attribute %d off", index);
            break;
        case 1:
            a->divisor = below(3);
            GL(VertexAttribDivisor)((GLuint)index, (GLuint)a->divisor);
            say("attribute %d divisor=%d", index, a->divisor);
            break;
        case 2:
            if (a->on && a->client) {  // the same memory says something else at the next draw
                mprotect(a->memory.map, a->memory.mapped - page, PROT_READ | PROT_WRITE);
                fill(a->memory.data, a->memory.size);
                say("attribute %d rewritten", index);
            }
            break;
        default: {
            const GLfloat value[] = {real(-1, 1), real(-1, 1), real(-1, 1), 1};
            GLfloat got[4] = {0};
            if (one_in(2)) GL(VertexAttrib4f)((GLuint)index, value[0], value[1], value[2], value[3]);
            else GL(VertexAttrib4fv)((GLuint)index, value);
            GL(GetVertexAttribfv)((GLuint)index, GL_CURRENT_VERTEX_ATTRIB, got);
            say("attribute %d value=%a,%a,%a,%a", index, got[0], got[1], got[2], got[3]);
        }
    }
}
static void (*bind_vertex_array_oes)(GLuint);  // as OpenGL ES 2 apps call it
static void step_array(void) {
    now->array = below(ARRAYS);
    (one_in(2) ? bind_vertex_array_oes : GL(BindVertexArray))(now->arrays[now->array]);
    GLint bound = -1;
    GL(GetIntegerv)(GL_ELEMENT_ARRAY_BUFFER_BINDING, &bound);
    say("array %d elements=%d", now->array, bound);
}
// How many vertices (and instances) every enabled attribute has data for.
static int vertices(int instances) {
    int least = 300;
    for (int i = 0; i < ATTRIBUTES; ++i) {
        struct attribute *a = &now->attributes[now->array][i];
        if (!a->on) continue;
        if (!a->client && a->generation != buffers[a->buffer].generation) {  // its buffer was deleted
            a->on = false;
            GL(DisableVertexAttribArray)((GLuint)i);
            continue;
        }
        if (!a->client && buffers[a->buffer].map) return 0;  // not while it is mapped
        const size_t size = a->client ? a->memory.size : buffers[a->buffer].size, one = element(a), stride = a->stride ? (size_t)a->stride : one;
        const int count = size < a->at + one ? 0 : (int)((size - a->at - one) / stride) + 1;
        if (a->divisor) { if ((instances + a->divisor - 1) / a->divisor > count) return 0; }
        else if (count < least) least = count;
    }
    return least;
}
static bool draw_ready(void) {
    const int b = buffer_with(1024);  // the block's 64 bytes, at an offset every driver takes
    if (b < 0) return false;
    GL(BindBufferRange)(GL_UNIFORM_BUFFER, 0, buffers[b].name, 256 * below(3), 64);
    return true;
}
// The index buffer that belongs to a vertex array: it is used without being bound again, and stays when its name is deleted
// while another array is bound.
static void step_array_elements(void) {
    enum { COUNT = 24, AT = 6 };
    GLushort index[AT / 2 + COUNT];
    const int array = from(1, ARRAYS - 1), before = now->array;
    now->array = array;
    GL(BindVertexArray)(now->arrays[array]);
    const int most = vertices(1);
    GLuint name = 0;
    GL(GenBuffers)(1, &name);
    for (size_t i = 0; i < sizeof(index) / sizeof(index[0]); ++i) index[i] = (GLushort)below(most > 0 ? most : 1);
    GL(BindBuffer)(GL_ELEMENT_ARRAY_BUFFER, name);
    GL(BufferData)(GL_ELEMENT_ARRAY_BUFFER, sizeof(index), index, GL_STATIC_DRAW);
    (one_in(2) ? bind_vertex_array_oes : GL(BindVertexArray))(now->arrays[0]);
    const bool early = one_in(2);
    if (early) GL(DeleteBuffers)(1, &name);
    GL(BindVertexArray)(now->arrays[array]);
    say("elements of array %d %s", array, early ? "deleted" : "kept");
    if (most >= 3 && draw_ready()) GL(DrawElements)(GL_TRIANGLES, COUNT, GL_UNSIGNED_SHORT, (const void *)AT);
    GL(BindBuffer)(GL_ELEMENT_ARRAY_BUFFER, 0);
    if (!early) GL(DeleteBuffers)(1, &name);
    now->array = before;
    GL(BindVertexArray)(now->arrays[before]);
    picture();
}
static void step_draw(void) {
    const int instances = one_in(3) ? from(1, 4) : 1, most = vertices(instances), mode = PICK(GL_TRIANGLES, GL_TRIANGLES, GL_TRIANGLE_STRIP, GL_TRIANGLE_FAN, GL_POINTS, GL_LINES, GL_LINE_LOOP);
    if (most < 3 || !draw_ready()) { say("nothing to draw"); return; }
    const int count = from(3, most < 60 ? most : 60), kind = below(8);
    const int type = below(3), unit = 1 << type;
    const GLenum gl_type = (GLenum[]){GL_UNSIGNED_BYTE, GL_UNSIGNED_SHORT, GL_UNSIGNED_INT}[type];
    const int highest = most > 200 ? 200 : most, indices = from(3, 90);
    const bool counted = one_in(4);
    if (counted) GL(BeginQuery)(GL_ANY_SAMPLES_PASSED, now->query);
    say("draw mode=%x kind=%d", mode, kind);
    if (kind < 2) {
        const int first = below(most - count + 1);
        if (instances > 1) GL(DrawArraysInstanced)((GLenum)mode, first, count, instances);
        else GL(DrawArrays)((GLenum)mode, first, count);
        say("arrays %d+%d x%d", first, count, instances);
    } else if (kind == 2 && now->array) {  // the command in a buffer; only with a vertex array object
        const int b = buffer_with(256);
        const GLuint command[] = {(GLuint)count, (GLuint)instances, 0, 0};
        if (b >= 0) {
            GL(BindBuffer)(GL_DRAW_INDIRECT_BUFFER, buffers[b].name);
            GL(BufferSubData)(GL_DRAW_INDIRECT_BUFFER, 32, sizeof(command), command);
            GL(DrawArraysIndirect)((GLenum)mode, (const void *)32);
            GL(BindBuffer)(GL_DRAW_INDIRECT_BUFFER, 0);
            say("indirect %d x%d", count, instances);
        }
    } else {
        struct block index = block_any((size_t)(indices * unit));
        for (int i = 0; i < indices; ++i) {
            const uint32_t value = (uint32_t)below(highest);
            memcpy(index.data + i * unit, &value, (size_t)unit);
        }
        const int b = now->array || one_in(2) ? buffer_with((size_t)(indices * unit) + 64) : -1;
        const void *where = index.data;
        if (now->array && b < 0) { block_free(&index); say("no index buffer"); goto done; }
        if (b >= 0) {
            const size_t at = (size_t)(below(8) * unit);
            GL(BindBuffer)(GL_ELEMENT_ARRAY_BUFFER, buffers[b].name);
            GL(BufferSubData)(GL_ELEMENT_ARRAY_BUFFER, (GLintptr)at, indices * unit, index.data);
            where = (const void *)at;
        } else {
            GL(BindBuffer)(GL_ELEMENT_ARRAY_BUFFER, 0);
        }
        if (instances > 1) GL(DrawElementsInstanced)((GLenum)mode, indices, gl_type, where, instances);
        else if (kind == 3) GL(DrawRangeElements)((GLenum)mode, 0, (GLuint)(highest - 1), indices, gl_type, where);
        else if (kind == 4) GL(DrawElementsBaseVertex)((GLenum)mode, indices, gl_type, where, 0);
        else GL(DrawElements)((GLenum)mode, indices, gl_type, where);
        say("elements %d of %d type=%x %s x%d", indices, highest, gl_type, b < 0 ? "client" : "buffer", instances);
        GL(BindBuffer)(GL_ELEMENT_ARRAY_BUFFER, 0);
        block_free(&index);
    }
done:
    if (counted) {
        GLuint passed = 99;
        GL(EndQuery)(GL_ANY_SAMPLES_PASSED);
        GL(GetQueryObjectuiv)(now->query, GL_QUERY_RESULT, &passed);
        say("passed=%u", passed);
    }
    picture();
}
static void step_capture(void) {
    const int most = vertices(1);
    if (most < 3 || !draw_ready()) { say("nothing to capture"); return; }
    const int count = from(1, most < 40 ? most : 40);
    buffer_new(CAPTURE, 40 * 24);
    GL(BindBufferBase)(GL_TRANSFORM_FEEDBACK_BUFFER, 0, buffers[CAPTURE].name);
    GL(Enable)(GL_RASTERIZER_DISCARD);
    GL(BeginTransformFeedback)(GL_POINTS);
    GL(DrawArrays)(GL_POINTS, 0, count);
    GL(EndTransformFeedback)();
    GL(Disable)(GL_RASTERIZER_DISCARD);
    GL(BindBufferBase)(GL_TRANSFORM_FEEDBACK_BUFFER, 0, 0);
    say("capture %d", count);
    buffer_hash(CAPTURE);
}
static void step_compute(void) {
    GL(BindBufferBase)(GL_SHADER_STORAGE_BUFFER, 1, buffers[STORAGE].name);
    GL(UseProgram)(compute);
    GL(Uniform1ui)(GL(GetUniformLocation)(compute, "add"), (GLuint)next());
    GL(DispatchCompute)((GLuint)from(1, 4), 1, 1);
    GL(MemoryBarrier)(GL_ALL_BARRIER_BITS);
    GL(UseProgram)(programs[now->program]);
    GLint bound = -1;
    GL(GetIntegeri_v)(GL_SHADER_STORAGE_BUFFER_BINDING, 1, &bound);
    say("compute bound=%d", bound == (GLint)buffers[STORAGE].name);
    buffer_hash(STORAGE);
}

// ── Pictures ──
static void step_clear(void) {
    if (one_in(2)) {
        GL(ClearColor)(real(0, 1), real(0, 1), real(0, 1), real(0, 1));
        GL(ClearDepthf)(real(0, 1));
        GL(ClearStencil)(below(256));
        GL(Clear)((GLbitfield)PICK(GL_COLOR_BUFFER_BIT, GL_DEPTH_BUFFER_BIT, GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT));
        say("clear");
    } else {
        struct block color = block_filled(16);
        GL(ClearBufferfv)(GL_COLOR, 0, (const GLfloat *)color.data);
        GL(ClearBufferfi)(GL_DEPTH_STENCIL, 0, real(0, 1), below(256));
        block_free(&color);
        say("clear buffer");
    }
    picture();
}
static void step_target(void) {
    now->target = below(TARGETS);
    bind_target();
    GLint type = -1;
    GL(GetFramebufferAttachmentParameteriv)(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &type);
    say("target %d type=%x", now->target, type);
    picture();
}
static void step_blit(void) {
    const bool scissor = GL(IsEnabled)(GL_SCISSOR_TEST);
    GL(Disable)(GL_SCISSOR_TEST);
    if (one_in(3)) {  // four samples a pixel, and resolved
        GL(BindFramebuffer)(GL_FRAMEBUFFER, now->multisampled);
        GL(ClearColor)(real(0, 1), real(0, 1), real(0, 1), 1);
        GL(Clear)(GL_COLOR_BUFFER_BIT);
        GL(BindFramebuffer)(GL_DRAW_FRAMEBUFFER, now->framebuffers[now->target]);
        GL(BlitFramebuffer)(0, 0, SIDE, SIDE, 0, 0, SIDE, SIDE, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        const GLenum color = GL_COLOR_ATTACHMENT0;
        GL(InvalidateFramebuffer)(GL_READ_FRAMEBUFFER, 1, &color);
        say("resolve");
    } else {
        const int source = (now->target + 1) % TARGETS, x = below(SIDE), y = below(SIDE), w = from(1, SIDE), h = from(1, SIDE);
        GL(BindFramebuffer)(GL_READ_FRAMEBUFFER, now->framebuffers[source]);
        GL(BlitFramebuffer)(0, 0, from(1, SIDE), from(1, SIDE), x, y, one_in(2) ? x + w : x - w, y + h, GL_COLOR_BUFFER_BIT, (GLenum)PICK(GL_NEAREST, GL_LINEAR));
        say("blit %d to %d", source, now->target);
    }
    bind_target();
    if (scissor) GL(Enable)(GL_SCISSOR_TEST);
    picture();
}
static void step_read(void) {
    const int w = from(1, SIDE), h = from(1, SIDE), x = below(SIDE - w + 1), y = below(SIDE - h + 1);
    const struct pixels p = layout(w, h, 1, 4, false);
    const int b = one_in(3) ? buffer_with(p.size + 64) : -1;
    pack(&p);
    if (b < 0) {
        struct block out = block_out(p.size);
        GL(ReadPixels)(x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, out.data);
        say("read %d,%d %dx%d row=%d skip=%d,%d align=%d", x, y, w, h, p.row_length, p.skip_pixels, p.skip_rows, p.alignment);
        say_hash("pixels", out.data, out.size);
        block_free(&out);
    } else {
        const size_t at = (size_t)below((int)(buffers[b].size - p.size) / 4 + 1) * 4;
        GL(BindBuffer)(GL_PIXEL_PACK_BUFFER, buffers[b].name);
        GL(ReadPixels)(x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, (void *)at);
        GL(BindBuffer)(GL_PIXEL_PACK_BUFFER, 0);
        say("read %d,%d %dx%d to b%d+%zu", x, y, w, h, b, at);
        buffer_hash(b);
    }
    pack(NULL);
}

// ── State ──
static void step_state(void) {
    const GLenum faces = (GLenum)PICK(GL_FRONT, GL_BACK, GL_FRONT_AND_BACK), compare = (GLenum)from(GL_NEVER, GL_ALWAYS);
    const int kind = below(15);
    say("state %d", kind);
#define FACTOR (GLenum)PICK(GL_ZERO, GL_ONE, GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR, GL_DST_COLOR, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_DST_ALPHA, GL_CONSTANT_COLOR, GL_SRC_ALPHA_SATURATE)
#define EQUATION (GLenum)PICK(GL_FUNC_ADD, GL_FUNC_SUBTRACT, GL_FUNC_REVERSE_SUBTRACT, GL_MIN, GL_MAX)
#define AFTER (GLenum)PICK(GL_KEEP, GL_ZERO, GL_REPLACE, GL_INCR, GL_DECR_WRAP, GL_INVERT)
    switch (kind) {
        case 0: GL(BlendFuncSeparate)(FACTOR, FACTOR, FACTOR, FACTOR); break;
        case 1: GL(BlendEquationSeparate)(EQUATION, EQUATION); break;
        case 2: GL(BlendColor)(real(0, 1), real(0, 1), real(0, 1), real(0, 1)); break;
        case 3: GL(ColorMask)(!one_in(4), !one_in(4), !one_in(4), !one_in(4)); break;
        case 4: GL(CullFace)(one_in(10) ? GL_LESS : faces); break;
        case 5: GL(DepthFunc)(compare); break;
        case 6: GL(DepthMask)(!one_in(3)); break;
        case 7: GL(DepthRangef)(real(0, 0.5f), real(0.5f, 1)); break;
        case 8: GL(FrontFace)((GLenum)PICK(GL_CW, GL_CCW)); break;
        case 9: GL(PolygonOffset)(real(-2, 2), real(-2, 2)); break;
        case 10: GL(SampleCoverage)(real(0, 1), one_in(2)); break;
        case 11: GL(Scissor)(below(SIDE / 2), below(SIDE / 2), from(1, SIDE), from(one_in(10) ? -1 : 1, SIDE)); break;
        case 12: GL(Viewport)(-below(20), -below(20), from(10, 90), from(10, 90)); break;
        case 13: GL(StencilFuncSeparate)(faces, compare, below(256), (GLuint)below(256)); break;
        default: GL(StencilOpSeparate)(faces, AFTER, AFTER, AFTER); GL(StencilMaskSeparate)(faces, (GLuint)below(256)); break;
    }
}
static void step_switch(void) {
    const GLenum what = (GLenum)PICK(GL_BLEND, GL_BLEND, GL_CULL_FACE, GL_DEPTH_TEST, GL_DITHER, GL_POLYGON_OFFSET_FILL, GL_SCISSOR_TEST, GL_STENCIL_TEST, GL_PRIMITIVE_RESTART_FIXED_INDEX, GL_SAMPLE_COVERAGE, GL_LINES);
    const bool on = one_in(2);
    if (on) GL(Enable)(what);
    else GL(Disable)(what);
    say("switch %x %d is=%d", what, on, GL(IsEnabled)(what));
}
static void step_questions(void) {
    static const struct { GLenum name; int count; } asked[] = {{GL_VIEWPORT, 4}, {GL_SCISSOR_BOX, 4}, {GL_COLOR_CLEAR_VALUE, 4}, {GL_DEPTH_RANGE, 2}, {GL_COLOR_WRITEMASK, 4}, {GL_BLEND_COLOR, 4},
        {GL_ALIASED_LINE_WIDTH_RANGE, 2}, {GL_MAX_VIEWPORT_DIMS, 2}, {GL_MAX_TEXTURE_SIZE, 1}, {GL_ACTIVE_TEXTURE, 1}, {GL_BLEND_SRC_RGB, 1}, {GL_STENCIL_WRITEMASK, 1}, {GL_DEPTH_FUNC, 1},
        {GL_UNPACK_ALIGNMENT, 1}, {GL_PACK_ROW_LENGTH, 1}, {GL_MAX_ELEMENT_INDEX, 1}, {GL_MAX_UNIFORM_BLOCK_SIZE, 1}, {GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, 1}, {GL_ARRAY_BUFFER_BINDING, 1},
        {GL_PIXEL_UNPACK_BUFFER_BINDING, 1}, {GL_SUBPIXEL_BITS, 1}, {GL_NUM_COMPRESSED_TEXTURE_FORMATS, 1}, {GL_MAJOR_VERSION, 1}, {GL_TRIANGLES, 1}};
    const int n = below((int)(sizeof(asked) / sizeof(asked[0]))), kind = below(4);
    struct block out = block_out((size_t)asked[n].count * (kind == 0 ? 1 : kind == 3 ? 8 : 4));
    switch (kind) {
        case 0: GL(GetBooleanv)(asked[n].name, out.data); break;
        case 1: GL(GetIntegerv)(asked[n].name, (GLint *)out.data); break;
        case 2: GL(GetFloatv)(asked[n].name, (GLfloat *)out.data); break;
        default: GL(GetInteger64v)(asked[n].name, (GLint64 *)out.data); break;
    }
    say("get %x as=%d", asked[n].name, kind);
    say_hash("answer", out.data, out.size);
    block_free(&out);
    GLint range[2] = {-1, -1}, bits = -1, samples[4] = {-1, -1, -1, -1};
    GL(GetShaderPrecisionFormat)((GLenum)PICK(GL_VERTEX_SHADER, GL_FRAGMENT_SHADER), (GLenum)from(GL_LOW_FLOAT, GL_HIGH_INT), range, &bits);
    GL(GetInternalformativ)(GL_RENDERBUFFER, formats[below(12)].internal, GL_SAMPLES, 4, samples);
    say("precision=%d,%d,%d samples=%d,%d", range[0], range[1], bits, samples[0], samples[1]);
}
static void step_sync(void) {
    const GLsync sync = GL(FenceSync)(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    GL(WaitSync)(sync, 0, GL_TIMEOUT_IGNORED);
    const GLenum answer = GL(ClientWaitSync)(sync, GL_SYNC_FLUSH_COMMANDS_BIT, 5000000000ull);
    GLint type = -1, status = -1;
    GLsizei length = -1;
    GL(GetSynciv)(sync, GL_OBJECT_TYPE, 1, &length, &type);
    GL(GetSynciv)(sync, GL_SYNC_STATUS, 1, NULL, &status);
    const int was = GL(IsSync)(sync);
    GL(DeleteSync)(sync);
    say("sync done=%d type=%x/%d status=%x is=%d", answer == GL_ALREADY_SIGNALED || answer == GL_CONDITION_SATISFIED, type, length, status, was);
}

// ── Contexts ──
static void context_use(int c) {
    egl_MakeCurrent(display, surface, surface, contexts[c].egl);
    current = c;
    now = &contexts[c];
}
static void context_begin(int c) {  // what contexts do not share
    context_use(c);
    GL(GenQueries)(1, &now->query);
    GL(GenVertexArrays)(ARRAYS - 1, now->arrays + 1);  // array 0 is the one without a name, where client memory is allowed
    GL(GenFramebuffers)(TARGETS, now->framebuffers);
    GLuint depth[TARGETS];  // not shared: radeonsi does not keep a depth buffer in step between two contexts
    GL(GenRenderbuffers)(TARGETS, depth);
    for (int t = 0; t < TARGETS; ++t) {
        GL(BindFramebuffer)(GL_FRAMEBUFFER, now->framebuffers[t]);
        GL(FramebufferTexture2D)(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target_textures[t], 0);
        GL(BindRenderbuffer)(GL_RENDERBUFFER, depth[t]);
        GL(RenderbufferStorageMultisample)(GL_RENDERBUFFER, 0, GL_DEPTH24_STENCIL8, SIDE, SIDE);
        GL(FramebufferRenderbuffer)(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depth[t]);
        say("%x", GL(CheckFramebufferStatus)(GL_FRAMEBUFFER));
        GL(Clear)(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    }
    GLuint samples;
    GL(GenRenderbuffers)(1, &samples);
    GL(BindRenderbuffer)(GL_RENDERBUFFER, samples);
    GL(RenderbufferStorageMultisample)(GL_RENDERBUFFER, 4, GL_RGBA8, SIDE, SIDE);
    GL(GenFramebuffers)(1, &now->multisampled);
    GL(BindFramebuffer)(GL_FRAMEBUFFER, now->multisampled);
    GL(FramebufferRenderbuffer)(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, samples);
    bind_target();
    GL(Viewport)(0, 0, SIDE, SIDE);
}
static void step_context(void) {
    step_buffer_unmap();
    GL(Finish)();
    context_use((current + 1) % CONTEXTS);
    // A change made elsewhere is seen once the object is bound again. For a buffer in a vertex array that means the next step_attribute.
    for (int array = 0; array < ARRAYS; ++array) {
        GL(BindVertexArray)(now->arrays[array]);
        for (int i = 0; i < ATTRIBUTES; ++i) {
            struct attribute *a = &now->attributes[array][i];
            if (a->on && !a->client) { a->on = false; GL(DisableVertexAttribArray)((GLuint)i); }
        }
    }
    GL(BindVertexArray)(now->arrays[now->array]);
    for (int t = 0; t < TEXTURES; ++t) { GL(ActiveTexture)(GL_TEXTURE0 + (GLenum)t); GL(BindTexture)(textures[t].target, textures[t].name); }
    GL(UseProgram)(programs[now->program]);
    bind_target();
    say("context %d", current);
    picture();
}

static const struct { void (*run)(void); int weight; } steps[] = {{step_draw, 24}, {step_attribute, 14}, {step_attribute_other, 8}, {step_array, 4}, {step_array_elements, 4}, {step_buffer_data, 5}, {step_buffer_sub_data, 5},
    {step_buffer_copy, 3}, {step_buffer_map, 9}, {step_buffer_unmap, 4}, {step_texture_new, 6}, {step_texture_sub, 7}, {step_texture_copy, 3}, {step_texture_image_copy, 2}, {step_texture_parameters, 4},
    {step_sampler, 2}, {step_program_new, 3}, {step_program_use, 3}, {step_uniform, 10}, {step_program_questions, 3}, {step_capture, 4}, {step_compute, 2}, {step_clear, 4}, {step_target, 3},
    {step_blit, 4}, {step_read, 7}, {step_state, 10}, {step_switch, 6}, {step_questions, 4}, {step_sync, 2}, {step_context, 3}};
enum { KINDS = sizeof(steps) / sizeof(steps[0]) };

static void begin(void) {
    for (int b = 0; b < ALL_BUFFERS; ++b) buffer_new(b, b == STORAGE ? 1024 : 8192);
    GL(GenTextures)(TARGETS, target_textures);
    for (int t = 0; t < TARGETS; ++t) {
        GL(BindTexture)(GL_TEXTURE_2D, target_textures[t]);
        GL(TexStorage2D)(GL_TEXTURE_2D, 1, GL_RGBA8, SIDE, SIDE);
    }
    GL(GenSamplers)(SAMPLERS, samplers);
    for (int c = CONTEXTS; c--;) context_begin(c);
    for (int t = 0; t < TEXTURES; ++t) texture_new(t);
    const char *source = "#version 310 es\nlayout(local_size_x=8) in;\nlayout(std430, binding=1) buffer Data { uint data[]; };\nuniform uint add;\n"
                         "void main() { data[gl_GlobalInvocationID.x] = data[gl_GlobalInvocationID.x] * 3u + add + gl_LocalInvocationIndex; }\n";
    const GLuint name = GL(CreateShader)(GL_COMPUTE_SHADER);
    GL(ShaderSource)(name, 1, &source, NULL);
    GL(CompileShader)(name);
    compute = GL(CreateProgram)();
    GL(AttachShader)(compute, name);
    GL(LinkProgram)(compute);
    for (int p = 0; p < PROGRAMS; ++p) program_new(p);
    now->array = 0;
    for (int i = 0; i < ATTRIBUTES; ++i) step_attribute();
}

int main(int argc, char **argv) {
    if (argc < 3) return 2;
    const uint64_t seed = strtoull(argv[1], NULL, 0);
    const int count = atoi(argv[2]);
    bool *skipped = calloc((size_t)count + 1, 1);
    for (char *at = argc > 3 ? strtok(argv[3], ",") : NULL; at; at = strtok(NULL, ","))
        if (atoi(at) < count) skipped[atoi(at)] = true;
    page = (size_t)sysconf(_SC_PAGESIZE);
    setvbuf(stdout, NULL, _IOLBF, 0);  // what came before a crash is there
    void *egl = open_library("libEGL.so.1"), *gles = open_library("libGLESv2.so.2");
#define X(n) if (!egl || !(egl_##n = (__typeof__(egl_##n))find(egl, "egl" #n))) { puts("SKIP: no egl" #n); return 77; }
    EGL_CALLS(X)
#undef X
    void *gl = open_library("libGL.so.1");  // where Bifrost has glReadPixels
#define X(n) if (!gles || !((gl_##n = (__typeof__(gl_##n))find(gles, "gl" #n)) || (gl && (gl_##n = (__typeof__(gl_##n))find(gl, "gl" #n))))) { puts("SKIP: no gl" #n); return 77; }
    GL_CALLS(X)
#undef X
    if (!(bind_vertex_array_oes = (void (*)(GLuint))egl_GetProcAddress("glBindVertexArrayOES"))) bind_vertex_array_oes = gl_BindVertexArray;
    display = egl_GetDisplay(EGL_DEFAULT_DISPLAY);
    const EGLint wanted[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
    const EGLint size[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE}, version[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 2, EGL_NONE};
    EGLConfig config;
    EGLint configs = 0;
    if (!egl_Initialize(display, NULL, NULL) || !egl_BindAPI(EGL_OPENGL_ES_API) || !egl_ChooseConfig(display, wanted, &config, 1, &configs) || !configs) { puts("SKIP: no EGL display for OpenGL ES 3"); return 77; }
    surface = egl_CreatePbufferSurface(display, config, size);
    for (int c = 0; c < CONTEXTS; ++c) contexts[c].egl = egl_CreateContext(display, config, c ? contexts[0].egl : EGL_NO_CONTEXT, version);
    if (!contexts[1].egl || !egl_MakeCurrent(display, surface, surface, contexts[0].egl)) { puts("SKIP: no OpenGL ES 3.2"); return 77; }
    random_begin(seed ^ 0x5eed);
    now = contexts;
    printf("begin");
    begin();
    printf(" error=%x\n", GL(GetError)());
    int total = 0;
    for (int i = 0; i < KINDS; ++i) total += steps[i].weight;
    for (int i = 0; i < count; ++i) {
        if (skipped[i]) continue;
        random_begin(seed * 0x9e3779b97f4a7c15ull + (uint64_t)i + 1);
        int chosen = 0, at = below(total);
        while (at >= steps[chosen].weight) at -= steps[chosen++].weight;
        printf("%d", i);
        steps[chosen].run();
        for (GLenum error; (error = GL(GetError)());) say("error=%x", error);
        putchar('\n');
    }
    printf("end");
    step_buffer_unmap();
    for (int b = 0; b < ALL_BUFFERS; ++b) buffer_hash(b);
    for (now->target = 0; now->target < TARGETS; ++now->target) { bind_target(); picture(); }
    putchar('\n');
    return 0;
}
_Static_assert(PLACE < PLACES, "more places than rows");
