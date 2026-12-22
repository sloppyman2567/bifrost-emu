// Shared by the EGL adapter's two halves: egl.c (the entry points a desktop driver cannot take) and egl_queue.c (window
// surfaces on a BufferQueue).
#pragma once
typedef void *Display;
typedef void *Surface;

// Sets the calling thread's next eglGetError result (egl.c).
__attribute__((visibility("hidden"))) void egl_fail(int error);

// The driver terminated `display` and its surfaces with it: gives their queues back (egl_queue.c).
__attribute__((visibility("hidden"))) void egl_queue_terminated(Display display);

Surface eglCreateWindowSurface(Display, void *config, void *window, const int *attributes);
unsigned eglDestroySurface(Display, Surface);
unsigned eglSwapBuffers(Display, Surface);
unsigned eglSwapBuffersWithDamageKHR(Display, Surface, const int *rectangles, int count);
unsigned eglSwapInterval(Display, int interval);
