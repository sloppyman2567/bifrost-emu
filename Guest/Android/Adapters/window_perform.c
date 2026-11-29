// A framework Surface with a host surface (a SurfaceView, a NativeActivity's window) mirrors the buffer state
// SurfaceFlinger composites with to that host surface. Every native_window_* setter, the NDK's and libgui's own,
// goes through ANativeWindow::perform (libgui Surface::hook_perform), so wrapping that one pointer sees them all:
// the buffer's user and requested sizes, its transform, and the reset a disconnect makes (Surface::disconnect keeps
// the user size). Crop and scaling mode are not mirrored: apps cannot set crop through the NDK, and without a crop
// the scaling mode changes nothing the host shows (BLASTBufferQueue::computeCrop, rejectBuffer).
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

// ANativeWindow up to perform (system/window.h and nativebase/nativebase.h, android15-release).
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
    QUERY_WIDTH = 0, QUERY_HEIGHT = 1, QUERY_DEFAULT_WIDTH = 6, QUERY_DEFAULT_HEIGHT = 7,
    SET_BUFFERS_TRANSFORM = 6, SET_BUFFERS_DIMENSIONS = 8, API_DISCONNECT = 14, SET_BUFFERS_USER_DIMENSIONS = 15,
};

// Tells the window's host surface about a perform call that succeeded (surface.c; a test double in tests).
__attribute__((visibility("hidden"))) void bifrost_window_perform_notify(void *window, int operation, int a, int b);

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
    pthread_mutex_unlock(&lock);
    int user_w = 0, user_h = 0, width = 0, height = 0;
    if (window->query && !window->query(window, QUERY_DEFAULT_WIDTH, &user_w) &&
            !window->query(window, QUERY_DEFAULT_HEIGHT, &user_h) && !window->query(window, QUERY_WIDTH, &width) &&
            !window->query(window, QUERY_HEIGHT, &height) && (user_w != width || user_h != height))
        bifrost_window_perform_notify(window, SET_BUFFERS_USER_DIMENSIONS, user_w, user_h);
    return 1;
}
