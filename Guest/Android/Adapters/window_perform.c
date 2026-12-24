// A framework Surface with a host surface (a SurfaceView, a NativeActivity's window) mirrors the buffer state
// SurfaceFlinger composites with to that host surface. Every native_window_* setter, the NDK's and libgui's own,
// goes through ANativeWindow::perform (libgui Surface::hook_perform), so wrapping that one pointer sees them all:
// the buffer's user and requested sizes, its transform, and the reset a disconnect makes (Surface::disconnect keeps
// the user size). Crop and scaling mode are not mirrored: apps cannot set crop through the NDK, and without a crop
// the scaling mode changes nothing the host shows (BLASTBufferQueue::computeCrop, rejectBuffer).
//
// Two more entries are wrapped for Vulkan, whose loader (libvulkan's swapchain.cpp) calls them on the same window: every
// dequeued buffer is stamped with the host surface it belongs to, which tells the driver module where to draw the image it
// makes of it, and the swap interval, 0 for MAILBOX, is mirrored.
#include <pthread.h>
#include <stdint.h>
#include "native_window.h"

// Tells the window's host surface about a perform call that succeeded (surface.c; a test double in tests).
__attribute__((visibility("hidden"))) void bifrost_window_perform_notify(void *window, int operation, int a, int b);
// Stamps a buffer the window handed out (surface.c; a test double in tests).
__attribute__((visibility("hidden"))) void bifrost_window_dequeue_notify(void *window, struct native_window_buffer *buffer);

typedef int (*perform_fn)(void *window, int operation, ...);
// libgui's hook_perform: every Surface has the same one, so one saved target serves every wrapped window.
__attribute__((visibility("hidden"))) perform_fn bifrost_real_perform;
int bifrost_perform_hook(void *window, int operation, ...);
__attribute__((visibility("hidden"))) int bifrost_perform_mirrored(void *window, int operation, uintptr_t a,
                                                                     uintptr_t b);

// The wrapper. Any other operation branches to the real perform with every register and stack argument untouched
// (some take a float or more than six arguments). The four mirrored ones take at most two integers, which AAPCS64
// passes in x2 and x3 whether the callee is variadic or not, so a plain C function can forward and then report them.
__asm__(
    ".text\n"
    ".p2align 2\n"
    ".globl bifrost_perform_hook\n"
    ".hidden bifrost_perform_hook\n"
    ".type bifrost_perform_hook, %function\n"
    "bifrost_perform_hook:\n"
    "    hint #34\n"  // bti c: reached through a function pointer
    "    cmp w1, #6\n"
    "    b.eq 1f\n"
    "    cmp w1, #8\n"
    "    b.eq 1f\n"
    "    cmp w1, #14\n"
    "    b.eq 1f\n"
    "    cmp w1, #15\n"
    "    b.eq 1f\n"
    "    adrp x16, bifrost_real_perform\n"
    "    ldr x16, [x16, :lo12:bifrost_real_perform]\n"
    "    br x16\n"
    "1:  b bifrost_perform_mirrored\n"
    ".size bifrost_perform_hook, .-bifrost_perform_hook\n");

int bifrost_perform_mirrored(void *window, int operation, uintptr_t a, uintptr_t b) {
    int result = bifrost_real_perform(window, operation, (int)a, (int)b);
    if (result == 0) bifrost_window_perform_notify(window, operation, (int)a, (int)b);
    return result;
}

// libgui's hook_dequeueBuffer and hook_setSwapInterval, shared by every Surface like its perform.
static int (*real_dequeue)(void *window, struct native_window_buffer **buffer, int *fence);
static int (*real_swap_interval)(void *window, int interval);

static int dequeue_hook(void *window, struct native_window_buffer **buffer, int *fence) {
    int result = real_dequeue(window, buffer, fence);
    if (result == 0 && *buffer) bifrost_window_dequeue_notify(window, *buffer);
    return result;
}

static int swap_interval_hook(void *window, int interval) {
    int result = real_swap_interval(window, interval);
    if (result == 0) bifrost_window_perform_notify(window, SWAP_INTERVAL, interval, 0);
    return result;
}

// Wraps a framework Surface's perform once. Returns 1 when it is wrapped, 0 for anything else (not a native window,
// or a perform that is not libgui's). A user size set before the host surface existed is reported now: the
// default-size queries return it, the size queries the queue's default.
__attribute__((visibility("hidden"))) int bifrost_hook_perform(void *native) {
    struct native_window_head *window = native;
    if (!window || (unsigned)window->magic != (unsigned)WINDOW_MAGIC) return 0;
    // A lock, not a compare-and-swap: the adapters link no compiler runtime for outlined atomics, and this runs once
    // per surface. The wrapper reads bifrost_real_perform only after it sees its own address in the window.
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    perform_fn current = __atomic_load_n(&window->perform, __ATOMIC_ACQUIRE);
    if (current == bifrost_perform_hook) { pthread_mutex_unlock(&lock); return 1; }
    if (!current || (bifrost_real_perform && bifrost_real_perform != current)) {
        pthread_mutex_unlock(&lock);
        return 0;
    }
    __atomic_store_n(&bifrost_real_perform, current, __ATOMIC_RELEASE);
    __atomic_store_n(&window->perform, bifrost_perform_hook, __ATOMIC_RELEASE);
    if (window->dequeue_buffer && window->set_swap_interval) {
        real_dequeue = window->dequeue_buffer;
        real_swap_interval = window->set_swap_interval;
        __atomic_store_n(&window->dequeue_buffer, dequeue_hook, __ATOMIC_RELEASE);
        __atomic_store_n(&window->set_swap_interval, swap_interval_hook, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&lock);
    int user_w = 0, user_h = 0, width = 0, height = 0;
    if (window->query && !window->query(window, QUERY_DEFAULT_WIDTH, &user_w) &&
            !window->query(window, QUERY_DEFAULT_HEIGHT, &user_h) && !window->query(window, QUERY_WIDTH, &width) &&
            !window->query(window, QUERY_HEIGHT, &height) && (user_w != width || user_h != height))
        bifrost_window_perform_notify(window, SET_BUFFERS_USER_DIMENSIONS, user_w, user_h);
    return 1;
}
