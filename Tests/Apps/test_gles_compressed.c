/* test_gles_compressed.c — ETC1/ETC2 and ASTC textures through every upload path.
 *
 * Uploads random blocks (they reach all five ETC2 colour modes; ASTC has its own mix) as each format and prints a hash of what a
 * shader samples, one line a case. Scripts/Testing/test_gles_compressed.sh runs it with the driver's decoder and with
 * Bifrost's (GraphicThunk/CompressedTextures) and compares the lines. Checked here: the GL state an upload may touch is
 * unchanged after each one, and calls ES rejects still fail.
 *
 * Build: make cross SRC=Tests/Apps/test_gles_compressed.c OUT=Tests/Apps/test_gles_compressed.elf
 * Needs host EGL + GLES 3.1, GPU access; no window. Exits 77 (skip) without them.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t bifrost_dlopen(const char *path, uint64_t mode) {
    register uint64_t x0 __asm__("x0") = (uint64_t)(uintptr_t)path;
    register uint64_t x1 __asm__("x1") = mode;
    register uint64_t x8 __asm__("x8") = 0x1002;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory");
    return x0;
}
static uint64_t bifrost_dlsym(uint64_t handle, const char *name) {
    register uint64_t x0 __asm__("x0") = handle;
    register uint64_t x1 __asm__("x1") = (uint64_t)(uintptr_t)name;
    register uint64_t x8 __asm__("x8") = 0x1003;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory");
    return x0;
}
#define EGL_FNS(X) \
    X(void *, eglGetDisplay, (uintptr_t)) \
    X(void *, eglGetProcAddress, (const char *)) \
    X(unsigned, eglInitialize, (void *, int *, int *)) \
    X(unsigned, eglBindAPI, (unsigned)) \
    X(unsigned, eglChooseConfig, (void *, const int *, void **, int, int *)) \
    X(void *, eglCreatePbufferSurface, (void *, void *, const int *)) \
    X(void *, eglCreateContext, (void *, void *, void *, const int *)) \
    X(unsigned, eglMakeCurrent, (void *, void *, void *, void *))
#define GLES_FNS(X) \
    X(const char *, glGetString, (unsigned)) \
    X(unsigned, glGetError, (void)) \
    X(void, glGetIntegerv, (unsigned, int *)) \
    X(void, glGetIntegeri_v, (unsigned, unsigned, int *)) \
    X(void, glGetInteger64i_v, (unsigned, unsigned, int64_t *)) \
    X(void, glGetTexLevelParameteriv, (unsigned, int, unsigned, int *)) \
    X(void, glGenTextures, (int, unsigned *)) \
    X(void, glDeleteTextures, (int, const unsigned *)) \
    X(void, glBindTexture, (unsigned, unsigned)) \
    X(void, glTexParameteri, (unsigned, unsigned, int)) \
    X(void, glTexStorage2D, (unsigned, int, unsigned, int, int)) \
    X(void, glTexStorage3D, (unsigned, int, unsigned, int, int, int)) \
    X(void, glCompressedTexImage2D, (unsigned, int, unsigned, int, int, int, int, const void *)) \
    X(void, glCompressedTexImage3D, (unsigned, int, unsigned, int, int, int, int, int, const void *)) \
    X(void, glCompressedTexSubImage2D, (unsigned, int, int, int, int, int, unsigned, int, const void *)) \
    X(void, glCompressedTexSubImage3D, (unsigned, int, int, int, int, int, int, int, unsigned, int, const void *)) \
    X(void, glPixelStorei, (unsigned, int)) \
    X(void, glGenBuffers, (int, unsigned *)) \
    X(void, glBindBuffer, (unsigned, unsigned)) \
    X(void, glBindBufferBase, (unsigned, unsigned, unsigned)) \
    X(void, glBindBufferRange, (unsigned, unsigned, unsigned, intptr_t, intptr_t)) \
    X(void, glBufferData, (unsigned, intptr_t, const void *, unsigned)) \
    X(void *, glMapBufferRange, (unsigned, intptr_t, intptr_t, unsigned)) \
    X(unsigned char, glUnmapBuffer, (unsigned)) \
    X(unsigned, glCreateShader, (unsigned)) \
    X(void, glShaderSource, (unsigned, int, const char *const *, const int *)) \
    X(void, glCompileShader, (unsigned)) \
    X(unsigned, glCreateProgram, (void)) \
    X(void, glAttachShader, (unsigned, unsigned)) \
    X(void, glLinkProgram, (unsigned)) \
    X(void, glDeleteProgram, (unsigned)) \
    X(void, glGetProgramiv, (unsigned, unsigned, int *)) \
    X(void, glUseProgram, (unsigned)) \
    X(void, glUniform4i, (int, int, int, int, int)) \
    X(void, glDispatchCompute, (unsigned, unsigned, unsigned)) \
    X(void, glMemoryBarrier, (unsigned))
#define X(ret, name, args) static ret (*name) args;
EGL_FNS(X) GLES_FNS(X)
#undef X

enum { TEX2D = 0x0DE1, CUBE = 0x8513, FACE = 0x8515, ARRAY = 0x8C1A, UNPACK = 0x88EC, SSBO = 0x90D2, COPY_READ = 0x8F36 };
#define ASTC(w, h, i) {"astc" #w "x" #h, 0x93B0 + i, 16, w, h}, {"astc" #w "x" #h "s", 0x93D0 + i, 16, w, h}
static const struct { const char *name; unsigned format; int bytes, bw, bh; } formats[] = {
    {"rgb8", 0x9274, 8, 4, 4}, {"srgb8", 0x9275, 8, 4, 4}, {"rgb8a1", 0x9276, 8, 4, 4}, {"srgb8a1", 0x9277, 8, 4, 4},
    {"rgba8", 0x9278, 16, 4, 4}, {"srgb8a8", 0x9279, 16, 4, 4}, {"etc1", 0x8D64, 8, 4, 4},
    ASTC(4, 4, 0), ASTC(5, 4, 1), ASTC(5, 5, 2), ASTC(6, 5, 3), ASTC(6, 6, 4), ASTC(8, 5, 5), ASTC(8, 6, 6), ASTC(8, 8, 7),
    ASTC(10, 5, 8), ASTC(10, 6, 9), ASTC(10, 8, 10), ASTC(10, 10, 11), ASTC(12, 10, 12), ASTC(12, 12, 13)};
enum { FORMATS = sizeof(formats) / sizeof(formats[0]), FIRST_ASTC = 7 };
static unsigned state_program, state_buffers[4], unpack_buffer, readers[2];
static uint8_t *blocks;
static int failures;

static int image_bytes(int f, int w, int h) {
    return (w + formats[f].bw - 1) / formats[f].bw * ((h + formats[f].bh - 1) / formats[f].bh) * formats[f].bytes;
}
static unsigned compute(const char *text) {
    unsigned shader = glCreateShader(0x91B9), program = glCreateProgram();
    int ok = 0;
    glShaderSource(shader, 1, &text, NULL);
    glCompileShader(shader);
    glAttachShader(program, shader);
    glLinkProgram(program);
    glGetProgramiv(program, 0x8B82, &ok);
    return ok ? program : 0;
}

/* State an upload may touch, set to values that are not the defaults. */
static const unsigned scalars[] = {0x8B8D, 0x90D3, COPY_READ, 0x88EF, 0x0CF5, 0x0CF2, 0x0CF3, 0x0CF4, 0x806D, 0x806E, 0x8069, 0x8C1D};
struct state { int scalar[12], buffer[3]; int64_t start[3], size[3]; };
static void set_state(void) {
    glUseProgram(state_program);
    glBindBufferRange(SSBO, 0, state_buffers[0], 256, 512);
    glBindBufferBase(SSBO, 1, state_buffers[1]);
    glBindBufferRange(SSBO, 2, state_buffers[3], 512, 1024);
    glBindBuffer(SSBO, state_buffers[2]);
    glBindBuffer(COPY_READ, state_buffers[3]);
}
static void get_state(struct state *s) {
    memset(s, 0, sizeof(*s));
    for (int i = 0; i < 12; i++) glGetIntegerv(scalars[i], &s->scalar[i]);
    for (unsigned i = 0; i < 3; i++) {
        glGetIntegeri_v(0x90D3, i, &s->buffer[i]);
        glGetInteger64i_v(0x90D4, i, &s->start[i]);
        glGetInteger64i_v(0x90D5, i, &s->size[i]);
    }
}
static struct state before;
/* Some queries are answered from Bifrost's own record of the state, so the app's program also has to run: it adds one to
 * the first word of the range bound to storage buffer 0. */
#define COUNTER "#version 310 es\nlayout(local_size_x=1) in; layout(std430,binding=0) buffer B { uint n; }; void main() { n += 1u; }"
static int counted(void) {
    static uint32_t expected;
    glDispatchCompute(1, 1, 1);
    glMemoryBarrier(0x200);
    glBindBuffer(SSBO, state_buffers[0]);
    const uint32_t *n = glMapBufferRange(SSBO, 256, 4, 1);
    const uint32_t value = n ? *n : 0;
    glUnmapBuffer(SSBO);
    glBindBuffer(SSBO, state_buffers[2]);
    return value == ++expected;
}
static void begin(int skip_pixels) {
    set_state();
    /* ES 3 ignores the unpack parameters for compressed uploads. */
    glPixelStorei(0x0CF5, 1);
    if (skip_pixels) { glPixelStorei(0x0CF2, 77); glPixelStorei(0x0CF3, 2); glPixelStorei(0x0CF4, 3); glPixelStorei(0x806E, 99); }
    get_state(&before);
}
static void end(const char *what) {
    struct state after;
    get_state(&after);
    const int ran = counted();
    unsigned error = glGetError();
    if (memcmp(&before, &after, sizeof(after)) || !ran || error) {
        printf("FAIL: %s: %s (error 0x%x)\n", what, error ? "GL error" : ran ? "GL state changed" : "the app's program did not run", error);
        failures++;
    }
    glPixelStorei(0x0CF5, 4); glPixelStorei(0x0CF2, 0); glPixelStorei(0x0CF3, 0); glPixelStorei(0x0CF4, 0); glPixelStorei(0x806E, 0);
}

/* FNV-1a over what a shader reads from one level and layer. */
static uint32_t sampled(unsigned target, int level, int layer, int w, int h) {
    static unsigned out;
    if (!out) glGenBuffers(1, &out);
    unsigned program = readers[target == ARRAY];
    glUseProgram(program);
    glBindBufferBase(SSBO, 0, out);
    glBufferData(SSBO, (intptr_t)w * h * 16, NULL, 0x88E9);
    glUniform4i(0, w, h, level, layer);
    glDispatchCompute((w + 7) / 8, (h + 7) / 8, 1);
    glMemoryBarrier(0x200 | 0x2000);
    const uint32_t *p = glMapBufferRange(SSBO, 0, (intptr_t)w * h * 16, 1);
    uint32_t hash = 2166136261u;
    for (int i = 0; p && i < w * h * 4; i++) hash = (hash ^ p[i]) * 16777619u;
    glUnmapBuffer(SSBO);
    return p ? hash : 0;
}
static unsigned texture(unsigned target) {
    unsigned t;
    glGenTextures(1, &t);
    glBindTexture(target, t);
    glTexParameteri(target, 0x2801, 0x2700);  /* NEAREST_MIPMAP_NEAREST */
    glTexParameteri(target, 0x2800, 0x2600);
    return t;
}
static void drop(unsigned t) { glDeleteTextures(1, &t); }

static void test_format(int f) {
    const unsigned format = formats[f].format;
    const int etc1 = format == 0x8D64, bw = formats[f].bw, bh = formats[f].bh;
    char what[96];
    unsigned t;
    /* A mip chain from a size that is not a multiple of four, one call a level. */
    t = texture(TEX2D);
    glTexParameteri(TEX2D, 0x813D, 8);  /* MAX_LEVEL */
    for (int level = 0, w = 301, h = 259; level < 9; level++, w = w > 1 ? w / 2 : 1, h = h > 1 ? h / 2 : 1) {
        begin(level & 1);
        glCompressedTexImage2D(TEX2D, level, format, w, h, 0, image_bytes(f, w, h), blocks + level * 64);
        end("image");
    }
    for (int level = 0, w = 301, h = 259; level < 9; level++, w = w > 1 ? w / 2 : 1, h = h > 1 ? h / 2 : 1)
        printf("%s image level %d %08x\n", formats[f].name, level, sampled(TEX2D, level, 0, w, h));
    int stored = 0;
    glGetTexLevelParameteriv(TEX2D, 0, 0x1003, &stored);
    fprintf(stderr, "stored %s %s\n", formats[f].name, stored == 0x8058 || stored == 0x8C43 ? "rgba8" : "driver");
    drop(t);
    /* Storage only, then nothing sampled: must be accepted. */
    t = texture(TEX2D);
    begin(0);
    glCompressedTexImage2D(TEX2D, 0, format, 64, 64, 0, image_bytes(f, 64, 64), NULL);
    end("image without data");
    drop(t);
    /* From an unpack buffer, large and small, at an offset. */
    static const int sizes[2] = {512, 32};
    for (int i = 0; i < 2; i++) {
        t = texture(TEX2D);
        glTexParameteri(TEX2D, 0x813D, 0);
        glBindBuffer(UNPACK, unpack_buffer);
        begin(1);
        glCompressedTexImage2D(TEX2D, 0, format, sizes[i], sizes[i], 0, image_bytes(f, sizes[i], sizes[i]), (void *)(uintptr_t)48);
        snprintf(what, sizeof(what), "%s unpack buffer %d", formats[f].name, sizes[i]);
        end(what);
        glBindBuffer(UNPACK, 0);
        printf("%s %08x\n", what, sampled(TEX2D, 0, 0, sizes[i], sizes[i]));
        drop(t);
    }
    if (etc1) return;  /* no immutable storage and no sub-images */
    /* Immutable storage, whole levels and a region that ends at the edge. */
    t = texture(TEX2D);
    begin(0);
    glTexStorage2D(TEX2D, 3, format, 1026, 514);
    glCompressedTexSubImage2D(TEX2D, 0, 0, 0, 1026, 514, format, image_bytes(f, 1026, 514), blocks);
    glCompressedTexSubImage2D(TEX2D, 1, 0, 0, 513, 257, format, image_bytes(f, 513, 257), blocks + 16);
    glCompressedTexSubImage2D(TEX2D, 2, 0, 0, 256, 128, format, image_bytes(f, 256, 128), blocks + 32);
    glCompressedTexSubImage2D(TEX2D, 0, 40 * bw, 25 * bh, 1026 - 40 * bw, 514 - 25 * bh, format, image_bytes(f, 1026 - 40 * bw, 514 - 25 * bh), blocks + 160);
    glCompressedTexSubImage2D(TEX2D, 0, 2 * bw, 3 * bh, 4 * bw, 5 * bh, format, image_bytes(f, 4 * bw, 5 * bh), blocks + 320);
    end("storage");
    glGetTexLevelParameteriv(TEX2D, 0, 0x1003, &stored);
    fprintf(stderr, "stored %s storage %s\n", formats[f].name, stored == 0x8058 || stored == 0x8C43 ? "rgba8" : "driver");
    printf("%s storage %08x %08x %08x\n", formats[f].name, sampled(TEX2D, 0, 0, 1026, 514), sampled(TEX2D, 1, 0, 513, 257),
           sampled(TEX2D, 2, 0, 256, 128));
    /* Rejected: a region off the block grid, a wrong size, a format the texture does not have. */
    unsigned errors[3];
    glCompressedTexSubImage2D(TEX2D, 0, 2, 0, 16, 16, format, image_bytes(f, 16, 16), blocks); errors[0] = glGetError();
    glCompressedTexSubImage2D(TEX2D, 0, 0, 0, 16, 16, format, 8, blocks); errors[1] = glGetError();
    glCompressedTexSubImage2D(TEX2D, 0, 0, 0, 16, 16, format ^ (f < FIRST_ASTC ? 1 : 0x60), image_bytes(f, 16, 16), blocks); errors[2] = glGetError();
    if (!errors[0] || !errors[1] || !errors[2]) { printf("FAIL: %s accepted a bad sub-image\n", formats[f].name); failures++; }
    printf("%s after errors %08x\n", formats[f].name, sampled(TEX2D, 0, 0, 1026, 514));
    drop(t);
    /* Array layers, in one call and into the middle. */
    t = texture(ARRAY);
    begin(0);
    glTexStorage3D(ARRAY, 1, format, 260, 132, 4);
    glCompressedTexSubImage3D(ARRAY, 0, 0, 0, 0, 260, 132, 4, format, image_bytes(f, 260, 132) * 4, blocks);
    glCompressedTexSubImage3D(ARRAY, 0, bw, 2 * bh, 1, 10 * bw, 5 * bh, 2, format, image_bytes(f, 10 * bw, 5 * bh) * 2, blocks + 96);
    end("array storage");
    for (int layer = 0; layer < 4; layer++)
        printf("%s array %d %08x\n", formats[f].name, layer, sampled(ARRAY, 0, layer, 260, 132));
    drop(t);
    t = texture(ARRAY);
    glTexParameteri(ARRAY, 0x813D, 0);
    begin(1);
    glCompressedTexImage3D(ARRAY, 0, format, 200, 140, 3, 0, image_bytes(f, 200, 140) * 3, blocks + 8 * 16);
    end("array image");
    printf("%s array image %08x\n", formats[f].name, sampled(ARRAY, 0, 2, 200, 140));
    drop(t);
    /* Cube faces: accepted without an error; the reader has no cube path. */
    t = texture(CUBE);
    begin(0);
    glTexStorage2D(CUBE, 1, format, 256, 256);
    for (unsigned face = 0; face < 6; face++)
        glCompressedTexSubImage2D(FACE + face, 0, 0, 0, 256, 256, format, image_bytes(f, 256, 256), blocks);
    end("cube storage");
    drop(t);
}

int main(int argc, char **argv) {
    (void)argv;
    setvbuf(stdout, NULL, _IOLBF, 0);
    uint64_t gles = bifrost_dlopen("libGLESv2.so.2", 1), egl = bifrost_dlopen("libEGL.so.1", 1);
    if (!gles || !egl) { printf("SKIP: GL thunks unavailable\n"); return 77; }
#define X(ret, name, args) name = (ret (*) args)(uintptr_t)bifrost_dlsym(egl, #name); if (!name) { printf("SKIP: no %s\n", #name); return 77; }
    EGL_FNS(X)
#undef X
#define X(ret, name, args) name = (ret (*) args)(uintptr_t)bifrost_dlsym(gles, #name); if (!name) { printf("SKIP: no %s\n", #name); return 77; }
    GLES_FNS(X)
#undef X
    if (argc > 1) {
        /* As Unreal Engine 4 does: these by name from EGL, the others from the library. */
        glTexStorage2D = (void (*)(unsigned, int, unsigned, int, int))eglGetProcAddress("glTexStorage2D");
        glTexStorage3D = (void (*)(unsigned, int, unsigned, int, int, int))eglGetProcAddress("glTexStorage3D");
        glGetString = (const char *(*)(unsigned))eglGetProcAddress("glGetString");
    }
    int major, minor, configs = 0;
    void *config, *display = eglGetDisplay(0);
    if (!display || !eglInitialize(display, &major, &minor)) { printf("SKIP: no EGL display\n"); return 77; }
    const int config_attrs[] = {0x3033, 1, 0x3040, 0x40, 0x3038}, surface_attrs[] = {0x3057, 4, 0x3056, 4, 0x3038};
    const int context_attrs[] = {0x3098, 3, 0x3038};
    eglBindAPI(0x30A0);
    if (!eglChooseConfig(display, config_attrs, &config, 1, &configs) || configs < 1) { printf("SKIP: no GLES3 config\n"); return 77; }
    void *surface = eglCreatePbufferSurface(display, config, surface_attrs);
    void *context = eglCreateContext(display, config, NULL, context_attrs);
    if (!surface || !context || !eglMakeCurrent(display, surface, surface, context)) { printf("SKIP: no GLES3 context\n"); return 77; }
    glGetIntegerv(0x821B, &major);
    glGetIntegerv(0x821C, &minor);
    if (major < 3 || (major == 3 && minor < 1)) { printf("SKIP: GLES %d.%d\n", major, minor); return 77; }
    fprintf(stderr, "renderer %s\n", glGetString(0x1F01));
    readers[0] = compute("#version 310 es\nlayout(local_size_x=8,local_size_y=8) in; precision highp float; precision highp int;"
        "layout(binding=0) uniform highp sampler2D t; layout(std430,binding=0) writeonly buffer O { uvec4 o[]; };"
        "layout(location=0) uniform ivec4 u; void main() { ivec2 p = ivec2(gl_GlobalInvocationID.xy);"
        "if (p.x < u.x && p.y < u.y) o[p.y*u.x+p.x] = floatBitsToUint(texelFetch(t, p, u.z)); }");
    readers[1] = compute("#version 310 es\nlayout(local_size_x=8,local_size_y=8) in; precision highp float; precision highp int;"
        "layout(binding=0) uniform highp sampler2DArray t; layout(std430,binding=0) writeonly buffer O { uvec4 o[]; };"
        "layout(location=0) uniform ivec4 u; void main() { ivec2 p = ivec2(gl_GlobalInvocationID.xy);"
        "if (p.x < u.x && p.y < u.y) o[p.y*u.x+p.x] = floatBitsToUint(texelFetch(t, ivec3(p, u.w), u.z)); }");
    state_program = compute(COUNTER);
    if (!readers[0] || !readers[1] || !state_program) { printf("FAIL: compute programs\n"); return 1; }
    const int total = 2 << 20;
    blocks = malloc(total);
    uint32_t r = 0x9e3779b9;
    for (int i = 0; i < total; i++) { r ^= r << 13; r ^= r >> 17; r ^= r << 5; blocks[i] = (uint8_t)(r >> 11); }
    static const uint8_t zeros[4096];
    glGenBuffers(4, state_buffers);
    for (int i = 0; i < 4; i++) { glBindBuffer(SSBO, state_buffers[i]); glBufferData(SSBO, 4096, zeros, 0x88E4); }
    glGenBuffers(1, &unpack_buffer);
    glBindBuffer(UNPACK, unpack_buffer);
    glBufferData(UNPACK, total, blocks, 0x88E4);
    glBindBuffer(UNPACK, 0);
    const int astc = strstr(glGetString(0x1F03), "GL_KHR_texture_compression_astc_ldr") != NULL;
    for (int f = 0; f < (astc ? FORMATS : FIRST_ASTC); f++) {
        if (f == FIRST_ASTC) {
            /* Random bits are mostly illegal blocks. Of four, one stays random, one is a constant colour and two get a 4x4 weight grid,
             * which fits every footprint: one or two planes, any precision, partitions and endpoint modes. */
            for (int i = 0; i < total; i += 16) {
                const unsigned pick = blocks[i + 15] >> 6, low = blocks[i] | blocks[i + 1] << 8;
                unsigned mode = low;
                if (pick >= 2) mode = (low & 0xFE10) | 0x40 | (1 + low % 3);
                else if (pick == 1) { mode = 0xFDFC; for (int b = 2; b < 8; b++) blocks[i + b] = 0xFF; }
                blocks[i] = (uint8_t)mode; blocks[i + 1] = (uint8_t)(mode >> 8);
            }
            glBindBuffer(UNPACK, unpack_buffer);
            glBufferData(UNPACK, total, blocks, 0x88E4);
            glBindBuffer(UNPACK, 0);
        }
        if (formats[f].format == 0x8D64) {
            /* ETC1 comes after the others: it has no blocks whose second base colour overflows (ETC2's extra modes), so rule them out. */
            for (int i = 0; i < total; i++) if ((i & 7) < 3) blocks[i] &= 0xDB;
            glBindBuffer(UNPACK, unpack_buffer);
            glBufferData(UNPACK, total, blocks, 0x88E4);
            glBindBuffer(UNPACK, 0);
        }
        test_format(f);
    }
    /* A program that is deleted while current must stay usable after an upload. */
    unsigned doomed = compute(COUNTER), t = texture(TEX2D);
    glTexParameteri(TEX2D, 0x813D, 0);
    set_state();
    glUseProgram(doomed);
    glDeleteProgram(doomed);
    glCompressedTexImage2D(TEX2D, 0, 0x9278, 256, 256, 0, image_bytes(4, 256, 256), blocks);
    if (!counted() || glGetError()) { printf("FAIL: the current program was lost\n"); failures++; }
    printf("deleted program %08x\n", sampled(TEX2D, 0, 0, 256, 256));
    drop(t);
    if (failures) { printf("FAILED: %d\n", failures); return 1; }
    printf("ALL PASS\n");
    return 0;
}
