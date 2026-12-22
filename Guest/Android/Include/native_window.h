// ANativeWindow up to perform (system/window.h and nativebase/nativebase.h, android15-release), for the adapters that
// call a framework Surface's own entries: the NDK header leaves the structure opaque.
#pragma once
#include <stddef.h>
#include <stdint.h>

struct native_window_head {
    int magic, version;
    void *reserved[4];
    void (*inc_ref)(void *);
    void (*dec_ref)(void *);
    uint32_t flags;
    int min_swap_interval, max_swap_interval;
    float xdpi, ydpi;
    intptr_t oem[4];
    void *set_swap_interval, *dequeue_buffer_deprecated, *lock_buffer_deprecated, *queue_buffer_deprecated;
    int (*query)(const void *window, int what, int *value);
    int (*perform)(void *window, int operation, ...);
};
_Static_assert(offsetof(struct native_window_head, query) == 144, "ANativeWindow::query offset");
_Static_assert(offsetof(struct native_window_head, perform) == 152, "ANativeWindow::perform offset");

enum {
    WINDOW_MAGIC = ('_' << 24) | ('w' << 16) | ('n' << 8) | 'd',  // ANDROID_NATIVE_WINDOW_MAGIC
    // The default sizes are the app's own when it set one, else the queue's.
    QUERY_WIDTH = 0, QUERY_HEIGHT = 1, QUERY_DEFAULT_WIDTH = 6, QUERY_DEFAULT_HEIGHT = 7,
    SET_BUFFERS_TRANSFORM = 6, SET_BUFFERS_DIMENSIONS = 8, SET_BUFFERS_FORMAT = 9, WINDOW_LOCK = 11,
    WINDOW_UNLOCK_AND_POST = 12, API_CONNECT = 13, API_DISCONNECT = 14, SET_BUFFERS_USER_DIMENSIONS = 15,
    SET_USAGE = 30,  // NATIVE_WINDOW_SET_USAGE64
};
