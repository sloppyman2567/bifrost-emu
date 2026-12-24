#include <errno.h>
#include <jni.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>
#include "Bifrost/AndroidGralloc.h"
#include "native_window.h"

struct surface_identity { jweak object; uint64_t id; struct surface_identity *next; };
static struct surface_identity *surfaces;
static uint64_t next_id;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
void *thunk_ANativeWindow_fromSurface(JNIEnv *, void *);
void *bifrost_platform_symbol(const char *);
static long window_call3(long operation, long a, long b, long c) {
    register long x0 __asm__("x0") = operation, x1 __asm__("x1") = a, x2 __asm__("x2") = b;
    register long x3 __asm__("x3") = c, x8 __asm__("x8") = 0x100e;
    __asm__ volatile("svc 0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x8) : "memory", "cc");
    return x0;
}
static long window_call(long operation, long a, long b) { return window_call3(operation, a, b, 0); }
static int shim(void *window) {
    uintptr_t value = (uintptr_t)window;
    return value >= 0xa90000000000ULL && value <= 0xa9000000ffffULL;
}
static void *platform_surface(JNIEnv *env, jobject object) {
    void *(*get)(JNIEnv *, jobject) = bifrost_platform_symbol("ANativeWindow_fromSurface");
    return get(env, object);
}
void *bifrost_surface_prepare(JNIEnv *env, jobject object);
void bifrost_surface_release(void *window);
void ANativeWindow_release(void *window);
__attribute__((visibility("hidden"))) int bifrost_hook_perform(void *native);  // window_perform.c

// A perform call on a framework Surface succeeded (window_perform.c): its host surface, if it has one, takes the
// same buffer state (op 29).
__attribute__((visibility("hidden"))) void bifrost_window_perform_notify(void *window, int operation, int a, int b) {
    long host = window_call(17, (long)window, 0);
    if (host > 0) window_call3(29, host, operation, (long)((uint64_t)(uint32_t)a << 32 | (uint32_t)b));
}

// A window with a host surface handed out a buffer. A write into the buffer's metadata page, not a mapping: the producer
// keeps its buffers for as long as it likes. Buffers of another allocator are left alone.
__attribute__((visibility("hidden"))) void bifrost_window_dequeue_notify(void *window, struct native_window_buffer *buffer) {
    int fd = bf_gralloc_handle_fd(buffer->handle);
    if (fd < 0) return;
    // `drawn` is cleared too: the next producer may be one that puts pixels in the buffer.
    struct { uint64_t surface; int32_t pid; uint32_t drawn; } stamp = {0, getpid(), 0};
    _Static_assert(offsetof(struct bf_gralloc_header, drawn) - offsetof(struct bf_gralloc_header, window_surface) == 12, "stamp");
    long host = window_call(17, (long)window, 0);
    if (host > 0) stamp.surface = (uint64_t)host;
    int saved = errno;
    (void)!pwrite(fd, &stamp, sizeof stamp, offsetof(struct bf_gralloc_header, window_surface));
    errno = saved;
}

void *bifrost_surface_prepare(JNIEnv *env, jobject object) {
    if (!env || !object) return NULL;
    pthread_mutex_lock(&lock);
    struct surface_identity **link = &surfaces;
    while (*link) {
        struct surface_identity *entry = *link;
        if ((*env)->IsSameObject(env, entry->object, NULL)) {
            *link = entry->next;
            (*env)->DeleteWeakGlobalRef(env, entry->object);
            free(entry);
            continue;
        }
        if ((*env)->IsSameObject(env, entry->object, object)) {
            uint64_t id = entry->id;
            pthread_mutex_unlock(&lock);
            void *host = thunk_ANativeWindow_fromSurface(env, (void *)(uintptr_t)id);
            void *native = platform_surface(env, object);
            // The host surface starts at the BufferQueue's size; SurfaceView
            // geometry updates it from then on.
            long size = 0;
            if (native) {
                int (*width)(void *) = bifrost_platform_symbol("ANativeWindow_getWidth");
                int (*height)(void *) = bifrost_platform_symbol("ANativeWindow_getHeight");
                int w = width(native), h = height(native);
                if (w > 0 && h > 0) size = (long)((uint64_t)(uint32_t)w << 32 | (uint32_t)h);
            }
            if (native && host && window_call3(15, (long)native, (long)host, size)) {
                void (*release)(void *) = bifrost_platform_symbol("ANativeWindow_release");
                release(native); return NULL;
            }
            if (native && host) bifrost_hook_perform(native);
            return native ? native : host;
        }
        link = &entry->next;
    }
    struct surface_identity *entry = calloc(1, sizeof(*entry));
    if (!entry) { pthread_mutex_unlock(&lock); return NULL; }
    entry->object = (*env)->NewWeakGlobalRef(env, object);
    if (!entry->object) { free(entry); pthread_mutex_unlock(&lock); return NULL; }
    entry->id = ++next_id;
    entry->next = surfaces;
    surfaces = entry;
    uint64_t id = entry->id;
    pthread_mutex_unlock(&lock);
    (void)id;
    return bifrost_surface_prepare(env, object);
}

// Drops the host reference bifrost_surface_prepare took, then its window.
void bifrost_surface_release(void *window) {
    if (!shim(window)) window_call(17, (long)window, 2);
    ANativeWindow_release(window);
}

// A real Android Surface always yields the image's genuine ANativeWindow.
// Only managed window preparation attaches it to a host EGL/pixel backing,
// owned by that preparation and by EGL surfaces. App references are not
// mirrored to the host: they also change through libnativewindow and
// sp<Surface> (HWUI's setSurface releases its fromSurface window there).
void *ANativeWindow_fromSurface(JNIEnv *env, jobject object) {
    if (!env || !object) return NULL;
    return platform_surface(env, object);
}
void ANativeWindow_acquire(void *window) {
    if (shim(window)) { extern void thunk_ANativeWindow_acquire(void *); thunk_ANativeWindow_acquire(window); return; }
    void (*call)(void *) = bifrost_platform_symbol("ANativeWindow_acquire");
    call(window);
}
void ANativeWindow_release(void *window) {
    if (shim(window)) { extern void thunk_ANativeWindow_release(void *); thunk_ANativeWindow_release(window); return; }
    void (*call)(void *) = bifrost_platform_symbol("ANativeWindow_release");
    call(window);
}
void ANativeWindow_free(void *window) { ANativeWindow_release(window); }
#define WINDOW_INT(name) \
int name(void *window) { \
    extern int thunk_##name(void *); \
    if (shim(window)) return thunk_##name(window); \
    int (*call)(void *) = bifrost_platform_symbol(#name); return call(window); \
}
WINDOW_INT(ANativeWindow_getFormat)
// EGL renders a host-aliased window into its host surface, which follows the
// SurfaceView's size; the BufferQueue keeps its creation size. Report the
// surface EGL draws, so the window and EGL surface sizes agree after resizes.
#define WINDOW_SIZE(name) \
int name(void *window) { \
    extern int thunk_##name(void *); \
    if (shim(window)) return thunk_##name(window); \
    long host = window_call(17, (long)window, 0); \
    if (host > 0) return thunk_##name((void *)host); \
    int (*call)(void *) = bifrost_platform_symbol(#name); return call(window); \
}
WINDOW_SIZE(ANativeWindow_getWidth)
WINDOW_SIZE(ANativeWindow_getHeight)
// An app library that imports this symbol fails to load without it (Bionic binds at dlopen), even if it never
// creates one. A host window handle has no SurfaceFlinger layer behind it: creation fails, as the NDK allows
// (NULL). A framework Surface goes to the image's library, which also returns NULL while the compositor
// connection (ISurfaceComposer.createConnection) is not served.
void *ASurfaceControl_createFromWindow(void *parent, const char *debug_name) {
    if (!parent || shim(parent)) return NULL;
    void *(*call)(void *, const char *) = bifrost_platform_symbol("ASurfaceControl_createFromWindow");
    return call ? call(parent, debug_name) : NULL;
}
// CPU drawing on a framework Surface is the image's BufferQueue path, the one Surface.lockCanvas takes. A host window
// handle has no CPU-visible buffers: locking fails, as the NDK allows (a negative status), and no Surface wraps it.
int ANativeWindow_lock(void *window, void *buffer, void *dirty) {
    if (shim(window)) return -EINVAL;
    int (*call)(void *, void *, void *) = bifrost_platform_symbol("ANativeWindow_lock");
    return call(window, buffer, dirty);
}
int ANativeWindow_unlockAndPost(void *window) {
    if (shim(window)) return -EINVAL;
    int (*call)(void *) = bifrost_platform_symbol("ANativeWindow_unlockAndPost");
    return call(window);
}
jobject ANativeWindow_toSurface(JNIEnv *env, void *window) {
    if (!window || shim(window)) return NULL;
    jobject (*call)(JNIEnv *, void *) = bifrost_platform_symbol("ANativeWindow_toSurface");
    return call(env, window);
}
// A framework Surface's size reaches its host surface through the perform hook (window_perform.c).
int ANativeWindow_setBuffersGeometry(void *window, int w, int h, int format) {
    extern int thunk_ANativeWindow_setBuffersGeometry(void *, int, int, int);
    if (shim(window)) return thunk_ANativeWindow_setBuffersGeometry(window,w,h,format);
    int (*call)(void *,int,int,int) = bifrost_platform_symbol("ANativeWindow_setBuffersGeometry");
    return call(window,w,h,format);
}
int ANativeWindow_setFrameRate(void *window, float rate, int compatibility) {
    extern int thunk_ANativeWindow_setFrameRate(void *,float,int);
    if (shim(window)) return thunk_ANativeWindow_setFrameRate(window,rate,compatibility);
    int (*call)(void *,float,int) = bifrost_platform_symbol("ANativeWindow_setFrameRate");
    return call(window,rate,compatibility);
}
int ANativeWindow_setFrameRateWithChangeStrategy(void *window, float rate, int compatibility, int strategy) {
    extern int thunk_ANativeWindow_setFrameRateWithChangeStrategy(void *,float,int,int);
    if (shim(window)) return thunk_ANativeWindow_setFrameRateWithChangeStrategy(window,rate,compatibility,strategy);
    int (*call)(void *,float,int,int) = bifrost_platform_symbol("ANativeWindow_setFrameRateWithChangeStrategy");
    return call(window,rate,compatibility,strategy);
}
