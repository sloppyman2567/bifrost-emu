// test_android_surface.c — Android NativeActivity surface layer v1.
//
// Exercises the ANativeWindow shim + EGL window-surface interception:
//   dlopen("libandroid.so")            -> thunk registration
//   ANativeWindow_fromSurface          -> shim handle (host SDL window)
//   getWidth/getHeight/getFormat       -> shim geometry
//   setBuffersGeometry                 -> geometry update
//   eglGetDisplay/Initialize/ChooseConfig/CreateWindowSurface(win!)
//                                      -> intercepted, host X11 window
//   eglMakeCurrent + glClear + eglSwapBuffers -> real pixels
//   eglQuerySurface                    -> dims match the shim
//
// Exit 0 = pass. Uses the raw dlopen/dlsym SVC trampolines (0x1002/0x1003)
// like the other thunk tests — no libc dl dependency.
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <stddef.h>
#include <string.h>
#include <unistd.h>
#include <math.h>

// ── Android NDK types (minimal) ───────────────────────────────────────
typedef struct ANativeWindow ANativeWindow;

// ── EGL constants (android/EGL headers subset) ────────────────────────
typedef void* EGLDisplay;
typedef void* EGLSurface;
typedef void* EGLContext;
typedef uintptr_t EGLConfig;
typedef int32_t EGLint;
#define EGL_DEFAULT_DISPLAY ((EGLDisplay)0)
#define EGL_NO_CONTEXT      ((EGLContext)0)
#define EGL_NO_SURFACE      ((EGLSurface)0)
#define EGL_SUCCESS         0x3000
#define EGL_NOT_INITIALIZED 0x3001
#define EGL_WIDTH           0x3057
#define EGL_HEIGHT          0x3056
#define EGL_BLUE_SIZE       0x3022
#define EGL_GREEN_SIZE      0x3023
#define EGL_RED_SIZE        0x3024
#define EGL_ALPHA_SIZE      0x3021
#define EGL_DEPTH_SIZE      0x3025
#define EGL_STENCIL_SIZE    0x3026
#define EGL_SURFACE_TYPE    0x3033
#define EGL_WINDOW_BIT      0x0004
#define EGL_RENDERABLE_TYPE 0x3040
#define EGL_OPENGL_BIT      0x0008
#define EGL_NONE            0x3038
#define EGL_OPENGL_API      0x30A2

// ── GL constants ──────────────────────────────────────────────────────
#define GL_COLOR_BUFFER_BIT 0x00004000

static uint64_t bifrost_dlopen(const char* path, uint64_t mode) {
    register uint64_t x0 __asm__("x0") = (uint64_t)(uintptr_t)path;
    register uint64_t x1 __asm__("x1") = mode;
    register uint64_t x8 __asm__("x8") = 0x1002;
    __asm__ volatile ("svc #0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory");
    return x0;
}
static uint64_t bifrost_dlsym(uint64_t handle, const char* name) {
    register uint64_t x0 __asm__("x0") = handle;
    register uint64_t x1 __asm__("x1") = (uint64_t)(uintptr_t)name;
    register uint64_t x8 __asm__("x8") = 0x1003;
    __asm__ volatile ("svc #0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory");
    return x0;
}
#define LOAD(h, T, name) do { \
    name = (T)(uintptr_t)bifrost_dlsym(h, #name); \
    if (!name) { printf("FAIL: dlsym %s\n", #name); return 1; } \
} while (0)

static int checks = 0;
static void chk(int ok, const char* what) {
    checks++;
    printf("  %s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) exit(1);
}

// ── ANativeWindow fn types + dlsym targets (variables named after the
//    symbols so the LOAD macro stringizes correctly) ───────────────────
typedef ANativeWindow* (*ANativeWindow_fromSurface_t)(void* env, void* surface);
typedef void        (*ANativeWindow_acquire_t)(ANativeWindow*);
typedef void        (*ANativeWindow_release_t)(ANativeWindow*);
typedef int32_t     (*ANativeWindow_getWidth_t)(ANativeWindow*);
typedef int32_t     (*ANativeWindow_getHeight_t)(ANativeWindow*);
typedef int32_t     (*ANativeWindow_getFormat_t)(ANativeWindow*);
typedef int32_t     (*ANativeWindow_setBuffersGeometry_t)(ANativeWindow*, int32_t, int32_t, int32_t);
typedef int32_t     (*ANativeWindow_setFrameRate_t)(ANativeWindow*, float, int8_t);
typedef int32_t     (*ANativeWindow_setFrameRateWithChangeStrategy_t)(ANativeWindow*, float, int8_t, int8_t);
static ANativeWindow_fromSurface_t ANativeWindow_fromSurface;
static ANativeWindow_acquire_t ANativeWindow_acquire;
static ANativeWindow_release_t ANativeWindow_release;
static ANativeWindow_getWidth_t ANativeWindow_getWidth;
static ANativeWindow_getHeight_t ANativeWindow_getHeight;
static ANativeWindow_getFormat_t ANativeWindow_getFormat;
static ANativeWindow_setBuffersGeometry_t ANativeWindow_setBuffersGeometry;
static ANativeWindow_setFrameRate_t ANativeWindow_setFrameRate;
static ANativeWindow_setFrameRateWithChangeStrategy_t ANativeWindow_setFrameRateWithChangeStrategy;

// ── EGL fn types ──────────────────────────────────────────────────────
typedef EGLDisplay  (*eglGetDisplay_t)(void* native_display);
typedef unsigned    (*eglInitialize_t)(EGLDisplay, EGLint*, EGLint*);
typedef unsigned    (*eglChooseConfig_t)(EGLDisplay, const EGLint*, EGLConfig*, EGLint, EGLint*);
typedef unsigned    (*eglBindAPI_t)(unsigned);
typedef EGLSurface  (*eglCreateWindowSurface_t)(EGLDisplay, EGLConfig, void*, const EGLint*);
typedef EGLContext  (*eglCreateContext_t)(EGLDisplay, EGLConfig, EGLContext, const EGLint*);
typedef unsigned    (*eglMakeCurrent_t)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
typedef unsigned    (*eglSwapBuffers_t)(EGLDisplay, EGLSurface);
typedef unsigned    (*eglQuerySurface_t)(EGLDisplay, EGLSurface, EGLint, EGLint*);
typedef unsigned    (*eglDestroySurface_t)(EGLDisplay, EGLSurface);
typedef unsigned    (*eglDestroyContext_t)(EGLDisplay, EGLContext);
typedef unsigned    (*eglTerminate_t)(EGLDisplay);
typedef unsigned    (*eglGetError_t)(void);
typedef const char* (*eglQueryString_t)(EGLDisplay, EGLint);
typedef unsigned    (*eglGetConfigAttrib_t)(EGLDisplay, EGLConfig, EGLint, EGLint*);
typedef unsigned    (*eglGetConfigs_t)(EGLDisplay, EGLConfig*, EGLint, EGLint*);
typedef EGLContext  (*eglGetCurrentContext_t)(void);
typedef EGLDisplay  (*eglGetCurrentDisplay_t)(void);
typedef EGLSurface  (*eglGetCurrentSurface_t)(EGLint);
typedef unsigned    (*eglQueryAPI_t)(void);
typedef unsigned    (*eglQueryContext_t)(EGLDisplay, EGLContext, EGLint, EGLint*);
typedef unsigned    (*eglSurfaceAttrib_t)(EGLDisplay, EGLSurface, EGLint, EGLint);
typedef unsigned    (*eglWaitClient_t)(void);
typedef void*       (*eglCreateSync_t)(EGLDisplay, unsigned, const intptr_t*);
typedef EGLint      (*eglClientWaitSync_t)(EGLDisplay, void*, EGLint, uint64_t);
typedef unsigned    (*eglGetSyncAttrib_t)(EGLDisplay, void*, EGLint, intptr_t*);
typedef unsigned    (*eglDestroySync_t)(EGLDisplay, void*);
typedef void*       (*eglCreateSyncKHR_t)(EGLDisplay, unsigned, const EGLint*);
typedef EGLint      (*eglClientWaitSyncKHR_t)(EGLDisplay, void*, EGLint, uint64_t);
typedef unsigned    (*eglGetSyncAttribKHR_t)(EGLDisplay, void*, EGLint, EGLint*);
typedef unsigned    (*eglDestroySyncKHR_t)(EGLDisplay, void*);
#define EGL_BAD_ATTRIBUTE         0x3004
#define EGL_CONFIG_ID             0x3028
#define EGL_DRAW                  0x3059
#define EGL_EXTENSIONS            0x3055
#define EGL_SWAP_BEHAVIOR         0x3093
#define EGL_BUFFER_DESTROYED      0x3095
#define EGL_SYNC_STATUS           0x30F1
#define EGL_SIGNALED              0x30F2
#define EGL_CONDITION_SATISFIED   0x30F6
#define EGL_SYNC_FENCE            0x30F9
#define EGL_SYNC_FLUSH_COMMANDS_BIT 0x0001
#define EGL_FOREVER               0xFFFFFFFFFFFFFFFFull

// ── GL fn types ───────────────────────────────────────────────────────
typedef void (*glViewport_t)(int, int, int, int);
typedef void (*glClearColor_t)(float, float, float, float);
typedef void (*glClear_t)(unsigned);
typedef void (*glReadPixels_t)(int, int, int, int, unsigned, unsigned, void*);

int main(int argc, char** argv) {
    int demo_seconds = 0;
    if (argc == 3 && !strcmp(argv[1], "--demo-seconds")) {
        char* end;
        long value = strtol(argv[2], &end, 10);
        if (*end || value < 1 || value > 60) return 2;
        demo_seconds = (int)value;
    } else if (argc != 1) return 2;
    printf("test_android_surface: start\n");

    // ── libandroid.so → ANativeWindow shims ─────────────────────────
    uint64_t hand = bifrost_dlopen("libandroid.so", 1);
    chk(hand != 0, "dlopen libandroid.so");
    LOAD(hand, ANativeWindow_fromSurface_t, ANativeWindow_fromSurface);
    LOAD(hand, ANativeWindow_acquire_t, ANativeWindow_acquire);
    LOAD(hand, ANativeWindow_release_t, ANativeWindow_release);
    LOAD(hand, ANativeWindow_getWidth_t, ANativeWindow_getWidth);
    LOAD(hand, ANativeWindow_getHeight_t, ANativeWindow_getHeight);
    LOAD(hand, ANativeWindow_getFormat_t, ANativeWindow_getFormat);
    LOAD(hand, ANativeWindow_setBuffersGeometry_t, ANativeWindow_setBuffersGeometry);
    LOAD(hand, ANativeWindow_setFrameRate_t, ANativeWindow_setFrameRate);
    LOAD(hand, ANativeWindow_setFrameRateWithChangeStrategy_t, ANativeWindow_setFrameRateWithChangeStrategy);

    // Raw thunk mode accepts explicit identities; managed apps use the JNI wrapper.
    ANativeWindow* win = ANativeWindow_fromSurface((void*)0x1234, (void*)0x5678);
    // The raw thunk opens a host window through the SDL3 backend. Without one there is nothing to check.
    if (!win) { printf("test_android_surface: SKIP (no host window backend)\n"); return 77; }
    chk(win != 0, "ANativeWindow_fromSurface returns a window");
    ANativeWindow* same = ANativeWindow_fromSurface((void*)0x1234, (void*)0x5678);
    chk(same == win, "same surface identity returns same window");
    ANativeWindow_release(same);
    chk(ANativeWindow_fromSurface((void*)0x1234, NULL) == NULL, "null surface rejected");
    chk(ANativeWindow_getWidth(win) > 0, "getWidth positive");
    chk(ANativeWindow_setFrameRate(win, 60.0f, 0) == 0, "content frame rate hint accepted");
    chk(ANativeWindow_setFrameRate(win, 0.0f, 1) == 0, "content frame rate hint cleared");
    chk(ANativeWindow_setFrameRateWithChangeStrategy(win, 24.0f, 1, 1) == 0,
        "frame rate change strategy accepted");
    chk(ANativeWindow_setFrameRate(NULL, 60.0f, 0) == -22, "null frame rate window rejected");
    chk(ANativeWindow_setFrameRate(win, -1.0f, 0) == -22, "negative frame rate rejected");
    chk(ANativeWindow_setFrameRate(win, NAN, 0) == -22, "NaN frame rate rejected");
    chk(ANativeWindow_setFrameRate(win, INFINITY, 0) == -22, "infinite frame rate rejected");
    chk(ANativeWindow_setFrameRate(win, 60.0f, 3) == -22, "invalid compatibility rejected");
    chk(ANativeWindow_setFrameRateWithChangeStrategy(win, 60.0f, 0, 2) == -22,
        "invalid change strategy rejected");
    chk(ANativeWindow_getHeight(win) > 0, "getHeight positive");
    chk(ANativeWindow_getFormat(win) == 1 /* WINDOW_FORMAT_RGBA_8888 */,
        "getFormat RGBA8888");
    // As on Android (libnativewindow, libgui): setBuffersGeometry sets the format and the buffers' user size,
    // never the window's. getWidth/getHeight query NATIVE_WINDOW_WIDTH/HEIGHT, which Surface::query passes to the
    // queue (its default size); getFormat is the set format, or the queue's default when it is 0.
    int base_width = ANativeWindow_getWidth(win);
    int base_height = ANativeWindow_getHeight(win);
    chk(ANativeWindow_setBuffersGeometry(win, 640, 480, 0) == 0,
        "setBuffersGeometry");
    chk(ANativeWindow_getWidth(win) == base_width && ANativeWindow_getHeight(win) == base_height,
        "buffer geometry leaves the window's size");
    // Android reads the size as unsigned and fails only when it allocates; the emulator refuses it here.
    chk(ANativeWindow_setBuffersGeometry(win, -1, 480, 0) == -22,
        "negative geometry rejected");
    chk(ANativeWindow_setBuffersGeometry(win, 0, 480, 0) == -22,
        "half-zero geometry rejected");
    chk(ANativeWindow_setBuffersGeometry(win, 640, 0, 0) == -22,
        "other half-zero geometry rejected");
    chk(ANativeWindow_setBuffersGeometry(win, 320, 240, 2) == 0 &&
        ANativeWindow_getFormat(win) == 2 /* WINDOW_FORMAT_RGBX_8888 */,
        "RGBX_8888 accepted and reported");
    chk(ANativeWindow_setBuffersGeometry(win, 0, 0, 0) == 0,
        "zero geometry restores base settings");
    chk(ANativeWindow_getWidth(win) == base_width &&
        ANativeWindow_getHeight(win) == base_height && ANativeWindow_getFormat(win) == 1,
        "base dimensions and format restored");
    ANativeWindow_acquire(win);
    ANativeWindow_release(win);

    // ── libEGL.so → EGL against the shim window ─────────────────────
    uint64_t hegl = bifrost_dlopen("libEGL.so.1", 1);
    if (!hegl) hegl = bifrost_dlopen("libEGL.so", 1);
    chk(hegl != 0, "dlopen libEGL");
    eglGetDisplay_t eglGetDisplay; eglInitialize_t eglInitialize;
    eglChooseConfig_t eglChooseConfig; eglBindAPI_t eglBindAPI;
    eglCreateWindowSurface_t eglCreateWindowSurface;
    eglCreateContext_t eglCreateContext; eglMakeCurrent_t eglMakeCurrent;
    eglSwapBuffers_t eglSwapBuffers; eglQuerySurface_t eglQuerySurface;
    eglDestroySurface_t eglDestroySurface; eglDestroyContext_t eglDestroyContext;
    eglTerminate_t eglTerminate; eglGetError_t eglGetError;
    LOAD(hegl, eglGetDisplay_t, eglGetDisplay);
    LOAD(hegl, eglInitialize_t, eglInitialize);
    LOAD(hegl, eglChooseConfig_t, eglChooseConfig);
    LOAD(hegl, eglBindAPI_t, eglBindAPI);
    LOAD(hegl, eglCreateWindowSurface_t, eglCreateWindowSurface);
    LOAD(hegl, eglCreateContext_t, eglCreateContext);
    LOAD(hegl, eglMakeCurrent_t, eglMakeCurrent);
    LOAD(hegl, eglSwapBuffers_t, eglSwapBuffers);
    LOAD(hegl, eglQuerySurface_t, eglQuerySurface);
    LOAD(hegl, eglDestroySurface_t, eglDestroySurface);
    LOAD(hegl, eglDestroyContext_t, eglDestroyContext);
    LOAD(hegl, eglTerminate_t, eglTerminate);
    LOAD(hegl, eglGetError_t, eglGetError);

    EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    chk(dpy != 0, "eglGetDisplay(EGL_DEFAULT_DISPLAY)");
    EGLint maj = 0, mnr = 0;
    chk(eglInitialize(dpy, &maj, &mnr) && maj > 0, "eglInitialize");

    // Desktop-GL-on-EGL config first (host Mesa usually supports it);
    // fall back to a plain window config (GLES/default renderable).
    // NOTE: host Mesa on a foreign (SDL-owned) wl_display occasionally
    // returns garbage *num_config with EGL_SUCCESS (observed ~50% of runs,
    // value differs each time — internal enumeration race). Retry until
    // the answer is sane; the plain-config query has never failed twice
    // in a row.
    EGLConfig cfgs[4];
    EGLint ncfg = 0;
    EGLint cfg_attribs_gl[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
        EGL_DEPTH_SIZE, 0, EGL_STENCIL_SIZE, 0,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
        EGL_NONE
    };
    EGLint cfg_attribs_plain[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
        EGL_NONE
    };
    int use_gl = 0;
    // EGL spec: *num_config receives the TOTAL number of matching configs
    // (may exceed config_size — only config_size entries are copied).
    // Host Mesa also refuses repeated eglChooseConfig on a foreign
    // wl_display with EGL_BAD_CONFIG, so the FIRST query must be accepted.
    ncfg = -1;
    unsigned e1 = 0;
    int ok_gl = eglChooseConfig(dpy, cfg_attribs_gl, cfgs, 4, &ncfg);
    e1 = eglGetError();
    printf("  INFO gl-bit: ok=%d ncfg=%d err=0x%x cfg0=%p\n", ok_gl, ncfg,
           e1, (void*)(uintptr_t)cfgs[0]);
    if (ok_gl && ncfg > 0) {
        use_gl = 1;
    } else {
        ncfg = -1;
        chk(eglChooseConfig(dpy, cfg_attribs_plain, cfgs, 4, &ncfg) &&
            ncfg > 0, "eglChooseConfig window config");
    }
    printf("  INFO eglChooseConfig: %d config(s), %s\n", ncfg,
           use_gl ? "desktop GL" : "default/GLES");
    printf("  INFO eglChooseConfig: %d config(s), %s\n", ncfg,
           use_gl ? "desktop GL" : "default/GLES");

    chk(eglBindAPI(use_gl ? EGL_OPENGL_API : 0x30A0 /*OPENGL_ES_API*/) != 0,
        "eglBindAPI");

    // THE interception point: win is an ANativeWindow shim handle — the
    // thunk substitutes the host native window behind our back.
    EGLSurface surf = eglCreateWindowSurface(dpy, cfgs[0], (void*)win, NULL);
    chk(surf != EGL_NO_SURFACE, "eglCreateWindowSurface(android shim)");
    chk(eglGetError() == EGL_SUCCESS, "no EGL error after create");

    EGLint ctx_attribs[] = { 0x3098 /*CONTEXT_CLIENT_VERSION*/, 2, EGL_NONE };
    EGLContext ctx = use_gl
        ? eglCreateContext(dpy, cfgs[0], EGL_NO_CONTEXT, NULL)
        : eglCreateContext(dpy, cfgs[0], EGL_NO_CONTEXT, ctx_attribs);
    chk(ctx != EGL_NO_CONTEXT, "eglCreateContext");
    chk(eglMakeCurrent(dpy, surf, surf, ctx) != 0, "eglMakeCurrent");

    uint64_t hgl = bifrost_dlopen(use_gl ? "libGL.so.1" : "libGLESv2.so", 1);
    if (!hgl) hgl = bifrost_dlopen("libGLESv2.so.2", 1);
    chk(hgl != 0, "dlopen GL library");
    glViewport_t glViewport; glClearColor_t glClearColor; glClear_t glClear;
    glReadPixels_t glReadPixels;
    LOAD(hgl, glViewport_t, glViewport);
    LOAD(hgl, glClearColor_t, glClearColor);
    LOAD(hgl, glClear_t, glClear);
    LOAD(hgl, glReadPixels_t, glReadPixels);
    glViewport(0, 0, base_width, base_height);
    glClearColor(0.15f, 0.35f, 0.75f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    unsigned char pixel[4] = {0};
    glReadPixels(base_width / 2, base_height / 2, 1, 1, 0x1908 /* RGBA */, 0x1401 /* UNSIGNED_BYTE */, pixel);
    chk(pixel[0] >= 36 && pixel[0] <= 40 && pixel[1] >= 87 && pixel[1] <= 91 &&
        pixel[2] >= 189 && pixel[2] <= 193, "rendered pixel matches clear color");
    chk(eglSwapBuffers(dpy, surf) != 0, "eglSwapBuffers (presents)");
    // Optional visible demo; the regular regression remains a single frame.
    for (int frame = 0; frame < demo_seconds * 60; ++frame) {
        float phase = (frame % 180) / 180.0f;
        glClearColor(phase, 0.35f, 1.0f - phase, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        if (!eglSwapBuffers(dpy, surf)) return 1;
        usleep(16667);
    }

    // With no buffer size set, the window's buffers are the queue's default size.
    EGLint qw = 0, qh = 0;
    chk(eglQuerySurface(dpy, surf, EGL_WIDTH, &qw) && qw == base_width,
        "eglQuerySurface width is the window's");
    chk(eglQuerySurface(dpy, surf, EGL_HEIGHT, &qh) && qh == base_height,
        "eglQuerySurface height is the window's");

    // ── EGL exports beyond the original subset (Android libEGL.map.txt) ──
    eglQueryString_t eglQueryString; eglGetConfigAttrib_t eglGetConfigAttrib;
    eglGetConfigs_t eglGetConfigs; eglGetCurrentContext_t eglGetCurrentContext;
    eglGetCurrentDisplay_t eglGetCurrentDisplay;
    eglGetCurrentSurface_t eglGetCurrentSurface; eglQueryAPI_t eglQueryAPI;
    eglQueryContext_t eglQueryContext; eglSurfaceAttrib_t eglSurfaceAttrib;
    eglWaitClient_t eglWaitClient;
    LOAD(hegl, eglQueryString_t, eglQueryString);
    LOAD(hegl, eglGetConfigAttrib_t, eglGetConfigAttrib);
    LOAD(hegl, eglGetConfigs_t, eglGetConfigs);
    LOAD(hegl, eglGetCurrentContext_t, eglGetCurrentContext);
    LOAD(hegl, eglGetCurrentDisplay_t, eglGetCurrentDisplay);
    LOAD(hegl, eglGetCurrentSurface_t, eglGetCurrentSurface);
    LOAD(hegl, eglQueryAPI_t, eglQueryAPI);
    LOAD(hegl, eglQueryContext_t, eglQueryContext);
    LOAD(hegl, eglSurfaceAttrib_t, eglSurfaceAttrib);
    LOAD(hegl, eglWaitClient_t, eglWaitClient);
    chk(eglGetCurrentContext() == ctx, "eglGetCurrentContext");
    chk(eglGetCurrentDisplay() == dpy, "eglGetCurrentDisplay");
    chk(eglGetCurrentSurface(EGL_DRAW) == surf, "eglGetCurrentSurface(EGL_DRAW)");
    chk(eglQueryAPI() == (use_gl ? EGL_OPENGL_API : 0x30A0u), "eglQueryAPI");
    EGLint ctx_cfg = 0, cfg_id = -1, nall = 0;
    chk(eglQueryContext(dpy, ctx, EGL_CONFIG_ID, &ctx_cfg) &&
        eglGetConfigAttrib(dpy, cfgs[0], EGL_CONFIG_ID, &cfg_id) && ctx_cfg == cfg_id,
        "eglQueryContext config id matches the chosen config");
    EGLConfig some[2] = {0, 0};
    EGLint nsome = 0;
    chk(eglGetConfigs(dpy, NULL, 0, &nall) && nall > 0 &&
        eglGetConfigs(dpy, some, 2, &nsome) && nsome == (nall < 2 ? nall : 2) && some[0],
        "eglGetConfigs count and fill");
    // Unity sets this on its window surface before rendering.
    EGLint behavior = 0;
    chk(eglSurfaceAttrib(dpy, surf, EGL_SWAP_BEHAVIOR, EGL_BUFFER_DESTROYED) &&
        eglQuerySurface(dpy, surf, EGL_SWAP_BEHAVIOR, &behavior) &&
        behavior == EGL_BUFFER_DESTROYED, "eglSurfaceAttrib(EGL_SWAP_BEHAVIOR)");
    chk(!eglSurfaceAttrib(dpy, surf, EGL_WIDTH, 1) && eglGetError() == EGL_BAD_ATTRIBUTE,
        "eglSurfaceAttrib rejects a read-only attribute");
    chk(eglWaitClient() != 0, "eglWaitClient");
    // Fence syncs: core entry points need EGL 1.5, the KHR ones the extension.
    const char* exts = eglQueryString(dpy, EGL_EXTENSIONS);
    if (maj > 1 || mnr >= 5) {
        eglCreateSync_t eglCreateSync; eglClientWaitSync_t eglClientWaitSync;
        eglGetSyncAttrib_t eglGetSyncAttrib; eglDestroySync_t eglDestroySync;
        LOAD(hegl, eglCreateSync_t, eglCreateSync);
        LOAD(hegl, eglClientWaitSync_t, eglClientWaitSync);
        LOAD(hegl, eglGetSyncAttrib_t, eglGetSyncAttrib);
        LOAD(hegl, eglDestroySync_t, eglDestroySync);
        void* sync = eglCreateSync(dpy, EGL_SYNC_FENCE, NULL);
        intptr_t status = 0;
        chk(sync && eglClientWaitSync(dpy, sync, EGL_SYNC_FLUSH_COMMANDS_BIT, EGL_FOREVER) ==
                        EGL_CONDITION_SATISFIED &&
            eglGetSyncAttrib(dpy, sync, EGL_SYNC_STATUS, &status) && status == EGL_SIGNALED &&
            eglDestroySync(dpy, sync), "EGL 1.5 fence sync");
    } else {
        printf("  INFO EGL %d.%d: core sync checks skipped\n", maj, mnr);
    }
    if (exts && strstr(exts, "EGL_KHR_fence_sync")) {
        eglCreateSyncKHR_t eglCreateSyncKHR; eglClientWaitSyncKHR_t eglClientWaitSyncKHR;
        eglGetSyncAttribKHR_t eglGetSyncAttribKHR; eglDestroySyncKHR_t eglDestroySyncKHR;
        LOAD(hegl, eglCreateSyncKHR_t, eglCreateSyncKHR);
        LOAD(hegl, eglClientWaitSyncKHR_t, eglClientWaitSyncKHR);
        LOAD(hegl, eglGetSyncAttribKHR_t, eglGetSyncAttribKHR);
        LOAD(hegl, eglDestroySyncKHR_t, eglDestroySyncKHR);
        void* sync = eglCreateSyncKHR(dpy, EGL_SYNC_FENCE, NULL);
        EGLint status = 0;
        chk(sync && eglClientWaitSyncKHR(dpy, sync, EGL_SYNC_FLUSH_COMMANDS_BIT, EGL_FOREVER) ==
                        EGL_CONDITION_SATISFIED &&
            eglGetSyncAttribKHR(dpy, sync, EGL_SYNC_STATUS, &status) && status == EGL_SIGNALED &&
            eglDestroySyncKHR(dpy, sync), "EGL_KHR_fence_sync through the extension exports");
    } else {
        printf("  INFO EGL_KHR_fence_sync not offered: KHR sync checks skipped\n");
    }

    // A second Android surface has independent backing and buffer geometry.
    ANativeWindow* layer = ANativeWindow_fromSurface((void*)0x1234, (void*)0x6789);
    chk(layer && layer != win, "second surface has distinct identity");
    int layer_width = ANativeWindow_getWidth(layer), layer_height = ANativeWindow_getHeight(layer);
    chk(ANativeWindow_setBuffersGeometry(layer, 128, 96, 1) == 0, "layer geometry");
    chk(ANativeWindow_getWidth(win) == base_width && ANativeWindow_getWidth(layer) == layer_width &&
        ANativeWindow_getHeight(layer) == layer_height,
        "layer buffer geometry resizes neither surface");
    EGLSurface layer_surface = eglCreateWindowSurface(dpy, cfgs[0], (void*)layer, NULL);
    chk(layer_surface != EGL_NO_SURFACE, "second EGL window surface");
    // The layer's buffers take its user size (Surface::dequeueBuffer: mReqWidth, else mUserWidth).
    chk(eglQuerySurface(dpy, layer_surface, EGL_WIDTH, &qw) && qw == 128 &&
        eglQuerySurface(dpy, layer_surface, EGL_HEIGHT, &qh) && qh == 96,
        "layer EGL surface has the layer's buffer size");
    chk(eglMakeCurrent(dpy, layer_surface, layer_surface, ctx), "make layer current");
    glViewport(0, 0, 128, 96);
    glClearColor(0.75f, 0.15f, 0.35f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glReadPixels(64, 48, 1, 1, 0x1908, 0x1401, pixel);
    chk(pixel[0] >= 189 && pixel[0] <= 193 && pixel[1] >= 36 && pixel[1] <= 40,
        "layer has independently rendered pixels");
    ANativeWindow_release(layer);
    chk(eglSwapBuffers(dpy, layer_surface), "EGL keeps released native window alive");
    chk(eglMakeCurrent(dpy, surf, surf, ctx), "restore primary current");
    chk(eglDestroySurface(dpy, layer_surface), "destroy layer EGL surface");
    chk(ANativeWindow_getWidth(layer) == -22, "retired layer handle rejected");
    chk(ANativeWindow_setFrameRate(layer, 60.0f, 0) == -22, "retired frame rate window rejected");

    // ── teardown ─────────────────────────────────────────────────────
    chk(eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT) != 0,
        "eglMakeCurrent(NULL)");
    chk(eglDestroySurface(dpy, surf) != 0, "eglDestroySurface");
    chk(eglDestroyContext(dpy, ctx) != 0, "eglDestroyContext");
    chk(eglTerminate(dpy) != 0, "eglTerminate");

    printf("test_android_surface: ALL PASS (%d checks)\n", checks);
    return 0;
}
