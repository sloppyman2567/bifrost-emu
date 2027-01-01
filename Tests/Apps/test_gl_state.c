/* test_gl_state.c — state that lives in the driver, and what the thunk remembers of it.
 *
 * The cases are what Scripts/Testing/graphics_fuzz.py found on 2027-01-01, each on its own:
 *   - glGet answers with the driver's values (the thunk used to answer from a mirror with other defaults),
 *   - floats next to integers reach the driver (glBlendColor, glVertexAttrib4f, glSamplerParameterf, glProgramUniform4f),
 *   - a buffer mapped for writing keeps the bytes that were not written, and new storage ends its mapping,
 *   - glReadPixels writes as far as the pack settings say, up to a page that cannot be written,
 *   - a texture name deleted and given out again in a shared context is not taken for the old one,
 *   - a vertex array keeps its index buffer when the buffer's name is deleted while another array is bound,
 *   - a deleted program stays in use until glUseProgram.
 *
 * Build:
 *   make cross SRC=Tests/Apps/test_gl_state.c OUT=Tests/Apps/test_gl_state.elf
 * Run (needs host EGL + GLES 3.1, GPU access; no window):
 *   ./bifrost-emu Tests/Apps/test_gl_state.elf
 * Exits 77 (skip) without them.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static uint64_t bifrost_call(uint64_t number, uint64_t a, uint64_t b) {
    register uint64_t x0 __asm__("x0") = a, x1 __asm__("x1") = b, x8 __asm__("x8") = number;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory");
    return x0;
}
static uint64_t gles, egl, gl;
static void *find(const char *name) {
    const uint64_t library = !strncmp(name, "egl", 3) ? egl : !strcmp(name, "glReadPixels") ? gl : gles; /* glReadPixels has no GLES row */
    return (void *)(uintptr_t)bifrost_call(0x1003, library, (uintptr_t)name);
}

typedef unsigned U;
#define CALLS(X) \
    X(void *, eglGetDisplay, (uintptr_t)) X(U, eglInitialize, (void *, int *, int *)) X(U, eglBindAPI, (U)) \
    X(U, eglChooseConfig, (void *, const int *, void **, int, int *)) X(void *, eglCreatePbufferSurface, (void *, void *, const int *)) \
    X(void *, eglCreateContext, (void *, void *, void *, const int *)) X(U, eglMakeCurrent, (void *, void *, void *, void *)) \
    X(void *, eglGetProcAddress, (const char *)) X(U, glGetError, (void)) X(void, glGetIntegerv, (U, int *)) X(void, glGetFloatv, (U, float *)) \
    X(void, glBlendColor, (float, float, float, float)) X(void, glVertexAttrib4f, (U, float, float, float, float)) \
    X(void, glGetVertexAttribfv, (U, U, float *)) X(void, glGenSamplers, (int, U *)) X(void, glSamplerParameterf, (U, U, float)) \
    X(void, glGetSamplerParameterfv, (U, U, float *)) X(void, glProgramUniform4f, (U, int, float, float, float, float)) \
    X(int, glGetUniformLocation, (U, const char *)) X(void, glGenBuffers, (int, U *)) X(void, glDeleteBuffers, (int, const U *)) \
    X(void, glBindBuffer, (U, U)) X(void, glBufferData, (U, intptr_t, const void *, U)) X(void *, glMapBufferRange, (U, intptr_t, intptr_t, U)) \
    X(unsigned char, glUnmapBuffer, (U)) X(void, glPixelStorei, (U, int)) X(void, glReadPixels, (int, int, int, int, U, U, void *)) \
    X(void, glGenTextures, (int, U *)) X(void, glDeleteTextures, (int, const U *)) X(void, glBindTexture, (U, U)) \
    X(void, glTexImage2D, (U, int, int, int, int, int, U, U, const void *)) X(void, glGetTexLevelParameteriv, (U, int, U, int *)) \
    X(void, glGenVertexArrays, (int, U *)) X(void, glBindVertexArray, (U)) X(U, glCreateShader, (U)) \
    X(void, glShaderSource, (U, int, const char *const *, const int *)) X(void, glCompileShader, (U)) X(U, glCreateProgram, (void)) \
    X(void, glAttachShader, (U, U)) X(void, glLinkProgram, (U)) X(void, glGetProgramiv, (U, U, int *)) X(void, glUseProgram, (U)) \
    X(void, glDeleteProgram, (U)) X(void, glDrawElements, (U, int, U, const void *)) X(void, glClearColor, (float, float, float, float)) \
    X(void, glClear, (U)) X(void, glViewport, (int, int, int, int)) X(void, glFinish, (void))
#define X(result, name, arguments) static result(*name) arguments;
CALLS(X)
#undef X

enum { DEPTH_FUNC = 0x0B74, LESS = 0x0201, BLEND_SRC_RGB = 0x80C9, BLEND_DST_RGB = 0x80C8, STENCIL_WRITEMASK = 0x0B98, BLEND_COLOR = 0x8005,
       CURRENT_VERTEX_ATTRIB = 0x8626, TEXTURE_MAX_LOD = 0x813B, ARRAY_BUFFER = 0x8892, ELEMENT_ARRAY_BUFFER = 0x8893, STATIC_DRAW = 0x88E4,
       MAP_READ = 1, MAP_WRITE = 2, PACK_ALIGNMENT = 0x0D05, PACK_ROW_LENGTH = 0x0D02, RGBA = 0x1908, UNSIGNED_BYTE = 0x1401, TEXTURE_2D = 0x0DE1,
       TEXTURE_WIDTH = 0x1000, CURRENT_PROGRAM = 0x8B8D, COLOR_BUFFER = 0x4000, TRIANGLES = 4, UNSIGNED_SHORT = 0x1403, LINK_STATUS = 0x8B82, SIDE = 16 };

static int failures;
#define CHECK(condition, ...) do { if (!(condition)) { failures++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); putchar('\n'); } } while (0)

static U program(void) {
    const char *sources[] = {"#version 310 es\nvoid main() { gl_Position = vec4(float(gl_VertexID & 1) * 4.0 - 1.0, float(gl_VertexID >> 1) * 4.0 - 1.0, 0, 1); }\n",
                             "#version 310 es\nprecision highp float; uniform vec4 tint; out vec4 color; void main() { color = tint; }\n"};
    const U name = glCreateProgram();
    for (int i = 0; i < 2; i++) {
        const U shader = glCreateShader(i ? 0x8B30 : 0x8B31);
        glShaderSource(shader, 1, &sources[i], NULL);
        glCompileShader(shader);
        glAttachShader(name, shader);
    }
    glLinkProgram(name);
    int ok = 0;
    glGetProgramiv(name, LINK_STATUS, &ok);
    CHECK(ok, "the program does not link");
    return name;
}

static void answers(void) {
    int value = -1;
    glGetIntegerv(DEPTH_FUNC, &value);
    CHECK(value == LESS, "a new context's depth function is %x", value);
    glGetIntegerv(BLEND_SRC_RGB, &value);
    CHECK(value == 1, "a new context's blend source is %x", value);
    glGetIntegerv(BLEND_DST_RGB, &value);
    CHECK(value == 0, "a new context's blend destination is %x", value);
}

static void floats(U used) {
    float got[4] = {0};
    glBlendColor(0.25f, 0.5f, 0.75f, 1.0f);
    glGetFloatv(BLEND_COLOR, got);
    CHECK(got[0] == 0.25f && got[1] == 0.5f && got[2] == 0.75f && got[3] == 1.0f, "blend color %f %f %f %f", got[0], got[1], got[2], got[3]);
    glVertexAttrib4f(1, -1.5f, 2.0f, 0.125f, 4.0f);
    glGetVertexAttribfv(1, CURRENT_VERTEX_ATTRIB, got);
    CHECK(got[0] == -1.5f && got[1] == 2.0f && got[2] == 0.125f && got[3] == 4.0f, "attribute %f %f %f %f", got[0], got[1], got[2], got[3]);
    U sampler;
    glGenSamplers(1, &sampler);
    glSamplerParameterf(sampler, TEXTURE_MAX_LOD, 2.5f);
    glGetSamplerParameterfv(sampler, TEXTURE_MAX_LOD, got);
    CHECK(got[0] == 2.5f, "max lod %f", got[0]);
    glProgramUniform4f(used, glGetUniformLocation(used, "tint"), 1, 0, 0, 1); /* red, as index_buffer() expects */
}

static void maps(void) {
    unsigned char bytes[256];
    memset(bytes, 0x11, sizeof(bytes));
    U buffer;
    glGenBuffers(1, &buffer);
    glBindBuffer(ARRAY_BUFFER, buffer);
    glBufferData(ARRAY_BUFFER, sizeof(bytes), bytes, STATIC_DRAW);
    unsigned char *map = glMapBufferRange(ARRAY_BUFFER, 0, sizeof(bytes), MAP_WRITE);
    CHECK(map, "no map for writing");
    if (!map) return;
    map[100] = 0x22;
    glUnmapBuffer(ARRAY_BUFFER);
    bytes[100] = 0x22;
    map = glMapBufferRange(ARRAY_BUFFER, 0, sizeof(bytes), MAP_READ);
    CHECK(map && !memcmp(map, bytes, sizeof(bytes)), "a map for writing changed bytes that were not written");
    /* still mapped */
    memset(bytes, 0x33, sizeof(bytes));
    glBufferData(ARRAY_BUFFER, sizeof(bytes), bytes, STATIC_DRAW);
    map = glMapBufferRange(ARRAY_BUFFER, 0, sizeof(bytes), MAP_READ);
    CHECK(map && !memcmp(map, bytes, sizeof(bytes)), "new storage did not end the mapping");
    CHECK(!glMapBufferRange(ARRAY_BUFFER, 0, 16, MAP_READ) && glGetError() == 0x0502, "a second map has to be refused with an error");
    glUnmapBuffer(ARRAY_BUFFER);
    glBindBuffer(ARRAY_BUFFER, 0);
}

static void pictures(void) {
    enum { WIDTH = 3, HEIGHT = 2, ROW = 9 };
    const size_t page = (size_t)sysconf(_SC_PAGESIZE), row = (ROW * 4 + 7) / 8 * 8, size = row * (HEIGHT - 1) + WIDTH * 4;
    unsigned char *pages = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0), *out = pages + page - size;
    mprotect(pages + page, page, PROT_NONE);
    glClearColor(0, 1, 0, 1);
    glClear(COLOR_BUFFER);
    glPixelStorei(PACK_ALIGNMENT, 8);
    glPixelStorei(PACK_ROW_LENGTH, ROW);
    memset(out, 0x55, size);
    glReadPixels(0, 0, WIDTH, HEIGHT, RGBA, UNSIGNED_BYTE, out);
    const unsigned char green[] = {0, 255, 0, 255};
    for (int y = 0; y < HEIGHT; y++)
        for (int x = 0; x < WIDTH; x++) CHECK(!memcmp(out + (size_t)y * row + x * 4, green, 4), "pixel %d,%d was not read back to its place", x, y);
    CHECK(out[WIDTH * 4] == 0x55, "the gap between two rows was written");
    glPixelStorei(PACK_ALIGNMENT, 4);
    glPixelStorei(PACK_ROW_LENGTH, 0);
    munmap(pages, 2 * page);
}

static void index_buffer(U used) {
    void (*bind)(U) = (void (*)(U))eglGetProcAddress("glBindVertexArrayOES"); /* as OpenGL ES 2 apps do it */
    if (!bind) bind = glBindVertexArray;
    const unsigned short index[] = {7, 7, 7, 0, 1, 2};
    U arrays[2], elements;
    glGenVertexArrays(2, arrays);
    glGenBuffers(1, &elements);
    bind(arrays[0]);
    glBindBuffer(ELEMENT_ARRAY_BUFFER, elements);
    glBufferData(ELEMENT_ARRAY_BUFFER, sizeof(index), index, STATIC_DRAW);
    bind(arrays[1]);
    glDeleteBuffers(1, &elements);
    bind(arrays[0]);
    glUseProgram(used);
    glClearColor(0, 0, 0, 1);
    glClear(COLOR_BUFFER);
    glDrawElements(TRIANGLES, 3, UNSIGNED_SHORT, (const void *)6);
    unsigned char pixel[4] = {0};
    glReadPixels(0, 0, 1, 1, RGBA, UNSIGNED_BYTE, pixel);
    CHECK(pixel[0] == 255 && !pixel[1] && !pixel[2], "drew %u,%u,%u with the array's own index buffer", pixel[0], pixel[1], pixel[2]);
    bind(0);
}

static void deleted_program(U used) {
    int value = -1;
    glUseProgram(used);
    glDeleteProgram(used);
    glGetIntegerv(CURRENT_PROGRAM, &value);
    CHECK(value == (int)used, "a deleted program in use reads as %d", value);
    glUseProgram(0);
    glGetIntegerv(CURRENT_PROGRAM, &value);
    CHECK(value == 0, "program %d is still in use", value);
}

static void shared_names(void *display, void *surface, void *first, void *second) {
    U old, name = 0;
    int width = 0;
    glGenTextures(1, &old);
    glBindTexture(TEXTURE_2D, old);
    glTexImage2D(TEXTURE_2D, 0, RGBA, 4, 4, 0, RGBA, UNSIGNED_BYTE, NULL);
    eglMakeCurrent(display, surface, surface, second);
    glDeleteTextures(1, &old);
    glGenTextures(1, &name);
    glBindTexture(TEXTURE_2D, name);
    glTexImage2D(TEXTURE_2D, 0, RGBA, 8, 8, 0, RGBA, UNSIGNED_BYTE, NULL);
    glFinish();
    eglMakeCurrent(display, surface, surface, first);
    if (name != old) { printf("note: the driver did not give the name out again\n"); return; }
    glBindTexture(TEXTURE_2D, name);
    glGetTexLevelParameteriv(TEXTURE_2D, 0, TEXTURE_WIDTH, &width);
    CHECK(width == 8, "the texture bound is the deleted one (%d wide)", width);
}

int main(void) {
    gles = bifrost_call(0x1002, (uintptr_t)"libGLESv2.so.2", 2);
    egl = bifrost_call(0x1002, (uintptr_t)"libEGL.so.1", 2);
    gl = bifrost_call(0x1002, (uintptr_t)"libGL.so.1", 2);
    if (!gles || !egl || !gl) { puts("SKIP: GL thunks unavailable"); return 77; }
#define X(result, name, arguments) if (!(name = (result(*) arguments)find(#name))) { puts("SKIP: no " #name); return 77; }
    CALLS(X)
#undef X
    void *display = eglGetDisplay(0), *config, *contexts[2];
    const int wanted[] = {0x3033 /* SURFACE_TYPE */, 1, 0x3040 /* RENDERABLE_TYPE */, 0x40, 0x3024, 8, 0x3023, 8, 0x3022, 8, 0x3021, 8, 0x3038};
    const int size[] = {0x3057, SIDE, 0x3056, SIDE, 0x3038}, version[] = {0x3098, 3, 0x30FB, 1, 0x3038};
    int count = 0;
    if (!eglInitialize(display, NULL, NULL) || !eglBindAPI(0x30A0) || !eglChooseConfig(display, wanted, &config, 1, &count) || !count) { puts("SKIP: no EGL display"); return 77; }
    void *surface = eglCreatePbufferSurface(display, config, size);
    contexts[0] = eglCreateContext(display, config, NULL, version);
    contexts[1] = contexts[0] ? eglCreateContext(display, config, contexts[0], version) : NULL;
    if (!contexts[1] || !eglMakeCurrent(display, surface, surface, contexts[0])) { puts("SKIP: no OpenGL ES 3.1"); return 77; }
    const U used = program();
    answers();
    floats(used);
    maps();
    pictures();
    index_buffer(used);
    deleted_program(used);
    shared_names(display, surface, contexts[0], contexts[1]);
    CHECK(glGetError() == 0, "an error is left");
    printf(failures ? "%d FAILED\n" : "ALL PASS\n", failures);
    return failures != 0;
}
