// EGL window surfaces on an ANativeWindow that has no host surface.
//
// A window the launcher prepared (surface.c) is backed by a host window: EGL draws straight into it and nothing here
// runs. Any other framework Surface is only a producer's end of a BufferQueue: one another process sent (Firefox renders
// in a GPU process, into its Activity's SurfaceView), or an ImageReader's. There, as Android's EGL drivers do, each
// swap hands a buffer of the queue to its consumer. The app draws into a host window that is never shown (window op 35),
// and eglSwapBuffers copies that frame into a locked buffer (op 36) and posts it. The consumer is unchanged: a
// SurfaceView's shows the frame like any other producer's (FrameworkSurfaces).
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include "egl_queue.h"
#include "native_window.h"

extern Surface thunk_eglCreateWindowSurface(Display, void *, void *, const int *);
extern unsigned thunk_eglDestroySurface(Display, Surface);
extern unsigned thunk_eglSwapBuffers(Display, Surface);
extern unsigned thunk_eglSwapBuffersWithDamageKHR(Display, Surface, const int *, int);
extern unsigned thunk_eglSwapInterval(Display, int);
extern Surface eglGetCurrentSurface(int);
extern void *eglGetCurrentContext(void);
extern unsigned eglMakeCurrent(Display, Surface, Surface, void *);

enum { BAD_ALLOC = 0x3003, BAD_NATIVE_WINDOW = 0x300B, BAD_SURFACE = 0x300D, DRAW = 0x3059, READ = 0x305A,
       API_CPU = 2, USAGE_CPU_READ_WRITE_OFTEN = 0x33, FORMAT_RGBA_8888 = 1, OP_WINDOW = 17, OP_OFFSCREEN = 35, OP_FRAME = 36 };

// ANativeWindow_Buffer (android/native_window.h).
struct window_buffer { int32_t width, height, stride, format; void *bits; uint32_t reserved[6]; };

struct queue_surface {
    Display display;
    Surface surface;
    struct native_window_head *window;
    long host;  // the offscreen window's handle
    int width, height;
    struct queue_surface *next;
};
static struct queue_surface *surfaces;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local int swap_interval = 1;  // EGL's default

static long window_call(long operation, long a, long b) {
    register long x0 __asm__("x0") = operation, x1 __asm__("x1") = a, x2 __asm__("x2") = b, x8 __asm__("x8") = 0x100e;
    __asm__ volatile("svc 0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory", "cc");
    return x0;
}
static long packed(int width, int height) { return (long)((uint64_t)(uint32_t)width << 32 | (uint32_t)height); }

// The size the queue's next buffer will have.
static int buffer_size(struct native_window_head *window, int *width, int *height) {
    return !window->query(window, QUERY_DEFAULT_WIDTH, width) && !window->query(window, QUERY_DEFAULT_HEIGHT, height)
            && *width > 0 && *height > 0;
}

static struct queue_surface *find(Surface surface) {
    pthread_mutex_lock(&lock);
    struct queue_surface *entry = surfaces;
    while (entry && entry->surface != surface) entry = entry->next;
    pthread_mutex_unlock(&lock);
    return entry;
}

Surface eglCreateWindowSurface(Display display, void *config, void *native, const int *attributes) {
    uintptr_t handle = (uintptr_t)native;
    int shim = handle >= 0xa90000000000ULL && handle <= 0xa9000000ffffULL;
    if (shim || window_call(OP_WINDOW, (long)native, 0) > 0)
        return thunk_eglCreateWindowSurface(display, config, native, attributes);
    struct native_window_head *window = native;
    if (!window || (unsigned)window->magic != (unsigned)WINDOW_MAGIC) { egl_fail(BAD_NATIVE_WINDOW); return NULL; }
    // One producer at a time, as for Android's EGL: a window that already has one refuses this one.
    if (window->perform(window, API_CONNECT, API_CPU)) { egl_fail(BAD_ALLOC); return NULL; }
    struct queue_surface *entry = calloc(1, sizeof(*entry));
    int width = 0, height = 0;
    // Surface::lock asks for buffers the CPU can reach only when it makes the connection itself.
    long host = entry && !window->perform(window, SET_USAGE, (uint64_t)USAGE_CPU_READ_WRITE_OFTEN)
            && !window->perform(window, SET_BUFFERS_FORMAT, FORMAT_RGBA_8888) && buffer_size(window, &width, &height)
            ? window_call(OP_OFFSCREEN, packed(width, height), 0) : 0;
    if (host <= 0) {
        window->perform(window, API_DISCONNECT, API_CPU);
        free(entry); egl_fail(BAD_ALLOC);
        return NULL;
    }
    // The host surface keeps its own reference to the window for as long as it lives.
    Surface surface = thunk_eglCreateWindowSurface(display, config, (void *)host, attributes);
    window_call(OP_WINDOW, host, 2);
    if (!surface) {  // the host's error stands
        window->perform(window, API_DISCONNECT, API_CPU);
        free(entry);
        return NULL;
    }
    window->inc_ref(window);
    entry->display = display; entry->surface = surface; entry->window = window;
    entry->host = host; entry->width = width; entry->height = height;
    pthread_mutex_lock(&lock);
    entry->next = surfaces; surfaces = entry;
    pthread_mutex_unlock(&lock);
    return surface;
}

// Gives back the queue of `surface`, or of every surface of `display` when it is null.
static void release_queues(Display display, Surface surface) {
    struct queue_surface *released = NULL;
    pthread_mutex_lock(&lock);
    for (struct queue_surface **link = &surfaces; *link;) {
        struct queue_surface *entry = *link;
        if (entry->display == display && (!surface || entry->surface == surface)) {
            *link = entry->next;
            entry->next = released; released = entry;
        } else link = &entry->next;
    }
    pthread_mutex_unlock(&lock);
    while (released) {  // outside the lock: a Binder call for a queue in another process
        struct queue_surface *entry = released;
        released = entry->next;
        entry->window->perform(entry->window, API_DISCONNECT, API_CPU);
        entry->window->dec_ref(entry->window);
        free(entry);
    }
}
void egl_queue_terminated(Display display) { release_queues(display, NULL); }

unsigned eglDestroySurface(Display display, Surface surface) {
    unsigned result = thunk_eglDestroySurface(display, surface);
    if (result) release_queues(display, surface);
    return result;
}

static unsigned post_frame(Display display, struct queue_surface *entry) {
    struct native_window_head *window = entry->window;
    if (eglGetCurrentSurface(DRAW) != entry->surface) { egl_fail(BAD_SURFACE); return 0; }
    struct window_buffer buffer;
    // An abandoned queue (its SurfaceView is gone) fails here, as it fails an Android driver's dequeueBuffer.
    if (window->perform(window, WINDOW_LOCK, &buffer, NULL)) { egl_fail(BAD_SURFACE); return 0; }
    // The frame is read from the read surface, which an app may have set to another one.
    Surface read = eglGetCurrentSurface(READ);
    void *context = eglGetCurrentContext();
    if (read != entry->surface) eglMakeCurrent(display, entry->surface, entry->surface, context);
    const int64_t frame[8] = {(int64_t)(intptr_t)buffer.bits, (int64_t)buffer.stride * 4, buffer.width, buffer.height,
                              entry->width, entry->height, (int64_t)(intptr_t)entry->surface, swap_interval};
    long copied = window_call(OP_FRAME, (long)frame, 0);
    if (read != entry->surface) eglMakeCurrent(display, entry->surface, read, context);
    int posted = window->perform(window, WINDOW_UNLOCK_AND_POST);
    if (copied || posted) { egl_fail(BAD_SURFACE); return 0; }
    // The surface takes the window's new size at a swap, as it does when a driver dequeues its next buffer.
    int width, height;
    if (buffer_size(window, &width, &height) && (width != entry->width || height != entry->height)
            && !window_call(OP_OFFSCREEN, packed(width, height), entry->host)) {
        entry->width = width; entry->height = height;
    }
    return 1;
}

unsigned eglSwapBuffers(Display display, Surface surface) {
    struct queue_surface *entry = find(surface);
    return entry ? post_frame(display, entry) : thunk_eglSwapBuffers(display, surface);
}
// The damage is a hint: a queue's buffer is written whole.
unsigned eglSwapBuffersWithDamageKHR(Display display, Surface surface, const int *rectangles, int count) {
    struct queue_surface *entry = find(surface);
    return entry ? post_frame(display, entry) : thunk_eglSwapBuffersWithDamageKHR(display, surface, rectangles, count);
}
unsigned eglSwapInterval(Display display, int interval) {
    unsigned result = thunk_eglSwapInterval(display, interval);
    if (result) swap_interval = interval < 0 ? 0 : interval;
    return result;
}
