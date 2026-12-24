// The perform hook (Guest/Android/Adapters/window_perform.c) on a fake ANativeWindow: install checks, mirroring of the
// four buffer-state operations that succeed, and untouched forwarding of every other call, including a float and
// arguments past the eight argument registers. The dequeue hook reports the buffers a window hands out, and the swap
// interval hook the interval it took.
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

int bifrost_hook_perform(void *native);

// The same layout window_perform.c asserts (ANativeWindow up to dequeueBuffer).
struct native_window_buffer;
struct fake_window {
    int magic, version;
    void *reserved[4];
    void (*inc_ref)(void *);
    void (*dec_ref)(void *);
    uint32_t flags;
    int min_swap_interval, max_swap_interval;
    float xdpi, ydpi;
    intptr_t oem[4];
    int (*set_swap_interval)(void *window, int interval);
    void *dequeue_buffer_deprecated, *lock_buffer_deprecated, *queue_buffer_deprecated;
    int (*query)(const void *window, int what, int *value);
    int (*perform)(void *window, int operation, ...);
    void *cancel_buffer_deprecated;
    int (*dequeue_buffer)(void *window, struct native_window_buffer **buffer, int *fence);
};

static int last_op = -1, last_a, last_b, wide_ok, float_ok;
static int perform(void *window, int operation, ...) {
    (void)window;
    va_list args;
    va_start(args, operation);
    last_op = operation;
    int result = 0;
    if (operation == 6 || operation == 14) {
        last_a = va_arg(args, int);
    } else if (operation == 8 || operation == 15) {
        last_a = va_arg(args, int); last_b = va_arg(args, int);
        if (last_a == 7) result = -22;  // a size Surface rejects: nothing is mirrored
    } else if (operation == 98) {
        float_ok = va_arg(args, double) == 1.5 && va_arg(args, int) == 9;
    } else if (operation == 99) {
        wide_ok = 1;
        for (int i = 1; i <= 10; ++i) wide_ok &= va_arg(args, int) == i * 11;
    }
    va_end(args);
    return result;
}
static int other_perform(void *window, int operation, ...) { (void)window; (void)operation; return 0; }
static int query(const void *window, int what, int *value) {
    (void)window;
    *value = what == 0 ? 1280 : what == 1 ? 720 : what == 6 ? 640 : what == 7 ? 360 : 0;
    return 0;
}

static int notified, notified_op, notified_a, notified_b;
void bifrost_window_perform_notify(void *window, int operation, int a, int b) {
    (void)window;
    ++notified; notified_op = operation; notified_a = a; notified_b = b;
}

static struct native_window_buffer *const handed_out = (struct native_window_buffer *)0x1000;
static int dequeue_result, stamped;
static int dequeue(void *window, struct native_window_buffer **buffer, int *fence) {
    (void)window;
    *buffer = dequeue_result ? NULL : handed_out;
    *fence = 3;
    return dequeue_result;
}
static int swap_interval(void *window, int interval) { (void)window; return interval > 1 ? -22 : 0; }
void bifrost_window_dequeue_notify(void *window, struct native_window_buffer *buffer) {
    stamped += window && buffer == handed_out;
}

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "window perform failed at %d\n", __LINE__); return 1; } } while (0)
int main(void) {
    struct fake_window window;
    memset(&window, 0, sizeof(window));
    window.magic = ('_' << 24) | ('w' << 16) | ('n' << 8) | 'd';
    window.query = query;
    window.perform = perform;
    window.dequeue_buffer = dequeue;
    window.set_swap_interval = swap_interval;
    struct fake_window bad = window;
    bad.magic = 0;
    CHECK(!bifrost_hook_perform(&bad) && bad.perform == perform);
    CHECK(!bifrost_hook_perform(NULL));
    // Installing reports the user size the app set before (default-size queries differ from the size queries).
    CHECK(bifrost_hook_perform(&window) == 1 && window.perform != perform);
    CHECK(notified == 1 && notified_op == 15 && notified_a == 640 && notified_b == 360);
    CHECK(bifrost_hook_perform(&window) == 1 && notified == 1);  // once
    CHECK(window.perform(&window, 15, 300, 200) == 0 && last_op == 15 && last_a == 300 && last_b == 200);
    CHECK(notified == 2 && notified_op == 15 && notified_a == 300 && notified_b == 200);
    CHECK(window.perform(&window, 8, 7, 7) == -22 && last_op == 8 && notified == 2);  // failed: not mirrored
    CHECK(window.perform(&window, 6, 4) == 0 && notified == 3 && notified_op == 6 && notified_a == 4);
    CHECK(window.perform(&window, 14, 1) == 0 && notified == 4 && notified_op == 14);
    // Everything else reaches the real perform as the caller passed it, and is not mirrored.
    CHECK(window.perform(&window, 98, 1.5, 9) == 0 && last_op == 98 && float_ok);
    CHECK(window.perform(&window, 99, 11, 22, 33, 44, 55, 66, 77, 88, 99, 110) == 0 && last_op == 99 && wide_ok);
    CHECK(window.perform(&window, 3, NULL) == 0 && last_op == 3 && notified == 4);
    // A buffer is reported once it is handed out, a swap interval once it is taken.
    struct native_window_buffer *buffer = NULL;
    int fence = 0;
    CHECK(window.dequeue_buffer(&window, &buffer, &fence) == 0 && buffer == handed_out && fence == 3 && stamped == 1);
    dequeue_result = -110;
    CHECK(window.dequeue_buffer(&window, &buffer, &fence) == -110 && stamped == 1);
    CHECK(window.set_swap_interval(&window, 0) == 0 && notified == 5 && notified_op == 0x1000 && notified_a == 0);
    CHECK(window.set_swap_interval(&window, 2) == -22 && notified == 5);
    // A window whose perform is not the one already wrapped is left alone.
    struct fake_window other = window;
    other.perform = other_perform;
    CHECK(!bifrost_hook_perform(&other) && other.perform == other_perform);
    puts("android_window_perform: checks passed");
    return 0;
}
