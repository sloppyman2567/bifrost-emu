// Surface.hpp — Android NativeActivity layer (v2).
//
// v1 scope: ANativeWindow shims for NativeActivity-style guest apps. A
// guest surface handle is a fake opaque pointer (0xA9xx… range) that the
// EGL interception in GraphicThunk::dispatch substitutes for the real
// host native window (X11 Window) when the guest calls
// eglCreateWindowSurface. Each live surface has its own native backing;
// managed adapters resolve Java object identity before thunking.
//
// v2 scope (2026-08): full NativeActivity lifecycle driver + ALooper +
// AInputQueue + AConfiguration + liblog stubs, so guest .so's built
// against android_native_app_glue boot under `bifrost-emu --android
// libfoo.so`. The manager plays the role of the Android framework:
//   - create_activity() synthesizes an ANativeActivity struct + callback
//     table in GUEST memory (modern 16-entry NDK layout;
//     BIFROST_ANDROID_LEGACY_CB=1 switches to the pre-API-26 layout);
//   - the emulator calls the guest's ANativeActivity_onCreate via the
//     borrow-CPU runner, then fires onStart/onResume/window callbacks —
//     each a GUEST function pointer read live from the callback table;
//   - glue threads block in our ALooper_pollAll thunk, which reports
//     readiness of registered fds (real ::poll on the resolved HOST fd —
//     guest pipes are real host pipes) and input-queue attachments;
//   - loopers are per guest thread (AOSP `Looper::getForThread` is
//     thread-local); each looper also carries that thread's
//     AChoreographer frame callbacks, dispatched on a 60 Hz
//     CLOCK_MONOTONIC tick from inside the owning thread's poll;
//   - ASensorManager reports a device with no sensors.
//   - SDL events are translated to AMotionEvent/AKeyEvent objects stored
//     host-side; AInputQueue_getEvent hands out stable guest handles and
//     the AMotionEvent_*/AKeyEvent_* getters read them back.
#ifndef FROST_ANDROID_SURFACE_HPP_
#define FROST_ANDROID_SURFACE_HPP_

#include "System/Android/Window/WindowBackend.hpp"
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace arm64emu {
class Memory;
class CPU;
}

struct VkDevice_T;
namespace frost {
class VulkanWindow;  // VulkanWindow.hpp, with its two records
struct VulkanFrameDevice;
struct VulkanFrame;

// Android keycode of a host key name ("escape", "f1", "a", "pageup", …: the
// keys host window backends report), 0 for "none", -1 when unknown.
int android_keycode_for_name(const std::string& name);
// Host key delivered to apps as KEYCODE_BACK (an Android keycode from
// android_keycode_for_name; 0 = none). Process-wide, set at startup:
// Activity back handling (onBackPressed) responds to KEYCODE_BACK.
void set_android_back_key(int android_keycode);
// The Android key sent for Enter (0 keeps KEYCODE_ENTER), and that key for an [android] enter_key name, -1 if unknown.
void set_android_enter_key(int android_keycode);
int android_enter_key_for_name(const std::string& name);

class AndroidSurfaceManager {
public:
    // Guest-visible shim handle range. Unmistakable, never a real pointer.
    static constexpr uint64_t kHandleBase = 0xA90000000000ULL;
    // ANativeWindow format codes (android/rect.h + nativewindow.h).
    static constexpr int32_t kFormatRGBA8888 = 1;
    static constexpr int32_t kFormatRGBX8888 = 2;
    static constexpr int32_t kBaseWidth = 800;
    static constexpr int32_t kBaseHeight = 600;

    // ── v2 handle ranges (same unmistakable 0xA9xx style) ──────────────
    static constexpr uint64_t kLooperBase = 0xA90001000000ULL;
    static constexpr uint64_t kQueueBase  = 0xA90002000000ULL;
    static constexpr uint64_t kEventBase  = 0xA90003000000ULL;
    // 0xA90004… is the fake AConfiguration handle (DisplayThunk.cpp).
    static constexpr uint64_t kChoreographerBase = 0xA90005000000ULL;
    static constexpr uint64_t kSensorManager     = 0xA90006000001ULL;
    static constexpr uint64_t kSensorQueueBase   = 0xA90007000000ULL;
    // The display clock: AChoreographer ticks and present pacing. Its period
    // follows the host display holding the window when it opens, up to 240 Hz,
    // or the Frame rate setting (Window/DisplayRefresh.hpp); 60 Hz before that
    // and when the rate is unknown. The managed framework's DisplayClock reads
    // the same period (window op 30) on the same CLOCK_MONOTONIC, so all of
    // them share one grid of boundaries.
    static constexpr int64_t kDefaultVsyncPeriodNs = (1000000000LL + 30) / 60;  // display_refresh::period_ns at 60 Hz
    int64_t vsync_period_ns() const { return vsync_period_ns_.load(std::memory_order_relaxed); }
    // A frame this close after its boundary still takes it (present_slot).
    static constexpr int64_t kPresentSlackNs = 1000000;

    // Borrow-CPU guest function runner (installed by the Emulator after
    // thunk init). Runs fn on `cpu` with x0..x7 = iargs and returns x0.
    using GuestRunner = std::function<uint64_t(
        arm64emu::CPU& cpu, uint64_t fn, const int64_t* iargs, size_t n_iargs)>;
    // Guest fd → host fd resolver (installed by the Emulator). Returns
    // -1 when the fd is not open or is not backed by a host descriptor.
    using FdResolver = std::function<int(int guest_fd)>;
    // Takes ownership of a host fd; returns its new close-on-exec guest fd, or -1.
    using FdPublisher = std::function<int(int host_fd)>;
    using FdCloser = std::function<void(int guest_fd)>;

    static AndroidSurfaceManager& instance();
    // Independent host adapter context, useful to embedders and plugins.
    // Throws if the backend cannot accept the initial geometry.
    explicit AndroidSurfaceManager(std::unique_ptr<AndroidWindowBackend> backend);
    ~AndroidSurfaceManager();

    // ── Wiring (Emulator side) ─────────────────────────────────────────
    void set_memory(arm64emu::Memory* m) { mem_ = m; }
    void set_runner(GuestRunner r);
    void set_fd_resolver(FdResolver r);
    // The host descriptor behind a guest fd, or -1 (see FdResolver).
    int host_fd(int guest_fd);
    void set_fd_publisher(FdPublisher publisher, FdCloser closer);
    int publish_fd(int host_fd);
    void close_fd(int guest_fd);

    // Backend owns its host window; no SDL pointer crosses this interface.
    bool open_host_window();
    // The same for a native app without the managed launcher. Nothing says what it is, so it keeps the screen on as a game does.
    bool open_native_app_window();
    // Android density for the window: 160 dpi per host pixel per desktop unit.
    int32_t density_dpi() const;
    // Pixel size of the display holding the window (Android's max bounds),
    // never smaller than the window; the window's own size when the backend
    // cannot report its display.
    void display_size(int32_t& width, int32_t& height) const;
    // The desktop's colour scheme: 2 dark, 1 light, 0 unknown (the window backend's system_theme()).
    int system_theme() const;
    // The desktop clipboard, shared as text with the play window while it has focus (the Clipboard setting,
    // BIFROST_ANDROID_CLIPBOARD=0, turns it off). After an EVENT_TYPE_CLIPBOARD event take_clipboard gives the new
    // desktop text (1; 0 none). share_clipboard sends the app's copy; empty clears only what the app put there.
    // Any thread: the window thread's pump makes the backend calls. -EPERM while sharing is off.
    int take_clipboard(std::string& text);
    int share_clipboard(std::string text);
    // Its picture, a whole PNG of at most BIFROST_WINDOW_CLIPBOARD_IMAGE_MAX bytes, by the same rules. An EVENT_TYPE_CLIPBOARD event
    // with action 1 says the desktop has one, which is read only when read_clipboard_image asks: the picture there then
    // (-ENOENT for none). Any thread; one that is not the window thread waits for the window thread's pump.
    int read_clipboard_image(std::string& png);
    int share_clipboard_image(std::string png);
    int set_window_identity(const std::string& title, const uint8_t* rgba, int32_t width, int32_t height);
    // The managed launcher's text input: while active the host reports committed
    // text and composition as EVENT_TYPE_TEXT events, in order with key events.
    // The rectangle anchors the composition in window pixels.
    int set_text_input(bool active, int32_t x, int32_t y, int32_t width, int32_t height);
    // A non-resizable app: the window keeps this pixel size and is scaled to fit the host window.
    int set_fixed_window(int32_t width, int32_t height);
    int set_window_orientation(int32_t axis);
    void close_host_window();
    bool ready() const { return window_open_; }
    // Commit geometry only when the backend accepts the host notification.
    int handle_host_resize(int32_t width, int32_t height);

    // ── ANativeWindow shims (v1 API, unchanged) ────────────────────────
    // ANativeWindow_fromSurface: returns a stable shim for this identity (0 on
    // failure — matches Android returning NULL without a valid surface).
    // Stable identity supplied by the managed JNI adapter (not a jobject address).
    // Identity zero is reserved for the NativeActivity primary surface.
    uint64_t from_surface(uint64_t identity = 0);
    // width/height (0 when unknown) seed the host surface size reported to the guest.
    int bind_native_window(uint64_t guest_window, uint64_t handle, int32_t width = 0, int32_t height = 0);
    uint64_t surface_handle(uint64_t guest_window) const;
    int present_pixels(uint64_t handle, int32_t x, int32_t y, int32_t w, int32_t h, const uint32_t* pixels);
    // Presents w x h pixels of RGBA_8888 rows (a gralloc buffer's bytes), row_stride bytes apart. An opaque
    // surface's alpha is ignored, as SurfaceFlinger ignores it on an opaque layer (SurfaceControl.OPAQUE, which a
    // SurfaceView without an alpha format sets): GPU producers often leave it zero.
    int present_rgba(uint64_t handle, int32_t x, int32_t y, int32_t w, int32_t h, const uint8_t* rows,
                     int64_t row_stride);
    // A surface's frame in window pixels and the size of the buffer scaled to it (SurfaceHolder.setFixedSize; the
    // frame's size otherwise). width()/height() report that holder size.
    int surface_geometry(uint64_t handle, int32_t x, int32_t y, int32_t w, int32_t h, int32_t buffer_w, int32_t buffer_h);
    // Window order: one layer directly below another. Each is a guest window, or a popup's id with kPopupLayer.
    static constexpr uint64_t kPopupLayer = uint64_t{1} << 63;
    int place_below(uint64_t layer, uint64_t sibling);
    static bool is_shim(uint64_t handle) {
        return handle >= kHandleBase && handle <= kHandleBase + 0xFFFF;
    }
    // References retain surface backing through Java and EGL ownership.
    void acquire(uint64_t handle);
    void release(uint64_t handle);
    void register_egl_surface(uint64_t egl_surface, uint64_t handle);
    void destroy_egl_surface(uint64_t egl_surface);
    bool present_egl_surface(uint64_t egl_surface, uint64_t egl_display = 0);
    // When this EGL surface's frame may reach the host (CLOCK_MONOTONIC ns),
    // or 0 for now (present_slot; swap interval 0 is unpaced).
    int64_t present_deadline(uint64_t egl_surface, int swap_interval);
    // Whether the host's own swap interval must be 0 for this EGL surface: present_deadline paces it, and the host's wait could
    // hold the app's render thread for as long as the window is hidden (AndroidWindowBackend::swap_waits_for_desktop).
    bool paces_without_host(uint64_t egl_surface);
    // The pacing rule behind present_deadline, given the time and the boundary
    // `last` the surface's previous frame took (0 for none; updated). A frame
    // in time for its boundary (last + swap_interval periods, kPresentSlackNs
    // late at most) waits for it, as SurfaceFlinger shows a buffer at a vsync
    // and an app swapping faster than the display is held to its rate. A frame
    // that missed it goes out at once and takes the next boundary: queueBuffer
    // never blocks a frame that is behind, and a game that paces itself with a
    // sleep would otherwise lose up to a period on every late frame.
    static int64_t present_slot(int64_t now, int64_t period, int swap_interval, int64_t& last);
    // The same for a frame of a Vulkan app on a surface: its window's own swap interval (native_window_perform).
    int64_t vulkan_deadline(uint64_t handle);
    // Shows a Vulkan app's finished image on the surface's layer through a host swapchain, without the CPU touching a
    // pixel. 0 when the frame's semaphores were taken; a negative errno when nothing was done and its pixels have to come
    // through present_rgba instead, which ends the swapchain. Any thread that holds the app's queue.
    int present_vulkan(uint64_t handle, const VulkanFrameDevice& device, const VulkanFrame& frame);
    // Returns when no such copy reads an image of the app any more.
    void drain_vulkan(uint64_t handle);
    // Before the host's vkDestroyDevice.
    void release_vulkan_device(VkDevice_T* device);
    int set_surface_opaque(uint64_t handle, bool opaque);
    // Managed framework popup windows, software-drawn by the guest (ops 9, 10, 34).
    int show_popup(uint32_t id, int32_t x, int32_t y, int32_t w, int32_t h, const uint32_t* argb);
    // A nonzero stride (pixels) selects premultiplied RGBA from a locked Surface image.
    // Zero selects the original tightly packed straight ARGB popup format.
    int update_popup(uint32_t id, int32_t x, int32_t y, int32_t w, int32_t h, const uint32_t* argb,
                     int32_t cx, int32_t cy, int32_t cw, int32_t ch, int32_t rgba_stride = 0);
    void remove_popup(uint32_t id);
    bool surface_opaque(uint64_t handle) const;

    int32_t width(uint64_t handle = 0) const;
    int32_t height(uint64_t handle = 0) const;
    int32_t format(uint64_t handle = 0) const;
    // The launcher's window size (and a layer's, for tests): both dimensions must be
    // zero or positive. Zero restores the adapter's base geometry/format.
    int32_t set_buffers_geometry(int32_t w, int32_t h, int32_t fmt, uint64_t handle = 0);
    // The app's ANativeWindow_setBuffersGeometry on a host window (libnativewindow: buffer format and user dimensions,
    // scaled to the window): any format, and only the buffers EGL draws into change size, stretched to the surface's
    // frame. Nothing resizes the window and width()/height() keep the default size. A zero size restores it, and
    // format 0 the default format (RGBA_8888). On the window itself only the format is kept: its EGL buffer stays the
    // window's size.
    int32_t native_window_geometry(uint64_t handle, int32_t w, int32_t h, int32_t fmt);
    // A perform call that succeeded on the framework Surface behind a host surface (window_perform.c, op 29), with
    // Surface::perform's meaning: SET_BUFFERS_USER_DIMENSIONS (15) and SET_BUFFERS_DIMENSIONS (8) take a width and a
    // height (both zero unsets), SET_BUFFERS_TRANSFORM (6) a transform, API_DISCONNECT (14) clears the requested size
    // and the transform. kSwapInterval takes what ANativeWindow::setSwapInterval was given. -EINVAL for any other
    // operation or value.
    static constexpr int32_t kSwapInterval = 0x1000;  // not one of Android's operations (window_perform.c)
    int32_t native_window_perform(uint64_t handle, int32_t operation, int32_t a, int32_t b);
    // An advisory content-rate hint; this backend keeps its current display mode.
    int32_t set_frame_rate(uint64_t handle, float rate, int8_t compatibility, int8_t strategy);

    // The host-side native window value host EGL expects for
    // eglCreateWindowSurface: X11 Window id on an X11-backed display,
    // wl_egl_window* on Wayland. 0 when unknown — callers must fail the
    // surface creation.
    uint64_t host_native_window(uint64_t handle = 0);
    // The native display the guest's eglGetDisplay(EGL_DEFAULT_DISPLAY)
    // should wrap so it lands on the SAME connection as the surface:
    // wl_display* on Wayland, Display* on X11. An Android process without a
    // window (an app's helper process) gets a connection of its own, which its
    // offscreen surfaces use too. Null when EGL is to choose.
    void* native_display() const;
    // A host window that is never shown, for an EGL surface on an ANativeWindow with no host surface: its frames leave
    // through the window's BufferQueue (window ops 35 and 36). A surface handle with one reference, 0 on failure;
    // set_buffers_geometry resizes it.
    uint64_t create_offscreen_surface(int32_t width, int32_t height);
    void set_android_runtime(bool android) { android_runtime_ = android; }
    bool android_runtime() const { return android_runtime_; }
    // Install at startup, before a host window or guest surface exists.
    bool install_window_backend(std::unique_ptr<AndroidWindowBackend> backend);
    const char* window_backend_name() const { return window_backend_->name(); }
    int set_task_visible(bool visible, const std::string& activation = {});
    // The pointer shape over the window (a BIFROST_WINDOW_CURSOR_* value), sent when the app's view
    // under the mouse resolves a different pointer icon.
    int set_cursor(int cursor);
    // Whether the desktop's screen must stay on (a BIFROST_WINDOW_AWAKE_* reason), sent when it changes.
    int set_awake(int reason);

    // ── NativeActivity lifecycle (v2) ──────────────────────────────────
    // ANativeActivityCallbacks slots (MODERN NDK layout — the first five
    // match every NDK version; the rest follow the API-26+ header).
    enum ActivityCb {
        CB_ON_START = 0,
        CB_ON_RESUME,
        CB_ON_SAVE_INSTANCE_STATE,
        CB_ON_PAUSE,
        CB_ON_STOP,
        CB_ON_DESTROY,
        CB_ON_WINDOW_FOCUS,
        CB_ON_NATIVE_WINDOW_CREATED,
        CB_ON_NATIVE_WINDOW_RESIZED,
        CB_ON_NATIVE_WINDOW_REDRAW_NEEDED,
        CB_ON_NATIVE_WINDOW_DESTROYED,
        CB_ON_INPUT_QUEUE_CREATED,
        CB_ON_INPUT_QUEUE_DESTROYED,
        CB_ON_CONTENT_RECT_CHANGED,
        CB_ON_CONFIGURATION_CHANGED,
        CB_ON_LOW_MEMORY,
        CB_COUNT
    };
    // Legacy (pre-API-26) callback-table slot numbers for the callbacks
    // we actually fire. BIFROST_ANDROID_LEGACY_CB=1 selects this table:
    //   start resume saveState pause stop configChanged lowMemory focus
    //   winCreated winDestroyed inputQCreated inputQDestroyed contentRect
    static int legacy_cb_slot(ActivityCb cb) {
        switch (cb) {
        case CB_ON_START:                    return 0;
        case CB_ON_RESUME:                   return 1;
        case CB_ON_SAVE_INSTANCE_STATE:      return 2;
        case CB_ON_PAUSE:                    return 3;
        case CB_ON_STOP:                     return 4;
        case CB_ON_CONFIGURATION_CHANGED:    return 5;
        case CB_ON_LOW_MEMORY:               return 6;
        case CB_ON_WINDOW_FOCUS:             return 7;
        case CB_ON_NATIVE_WINDOW_CREATED:    return 8;
        case CB_ON_NATIVE_WINDOW_DESTROYED:  return 9;
        case CB_ON_INPUT_QUEUE_CREATED:      return 10;
        case CB_ON_INPUT_QUEUE_DESTROYED:    return 11;
        case CB_ON_CONTENT_RECT_CHANGED:     return 12;
        default:                             return -1;
        }
    }
    static bool legacy_callbacks() {
        static const bool legacy =
            getenv("BIFROST_ANDROID_LEGACY_CB") != nullptr;
        return legacy;
    }

    // Synthesize the ANativeActivity + callback table + path strings in
    // guest memory. Returns the activity guest address (0 on failure).
    uint64_t create_activity();
    uint64_t activity_addr() const { return activity_addr_; }

    // Fire lifecycle callback `cb` (x0 = activity, x1.. = extra args)
    // through the borrow-CPU runner, reading the function pointer LIVE
    // from the guest callback table (the guest fills it during onCreate).
    // Returns x0 from the callback. No-op (returns 0) when unset.
    uint64_t fire_activity_cb(arm64emu::CPU& cpu, ActivityCb cb,
                              const int64_t* extra = nullptr,
                              size_t n_extra = 0);

    // Input queue handle handed to the guest via onInputQueueCreated.
    uint64_t input_queue_handle() const { return kQueueBase | 1; }
    static bool is_queue(uint64_t h) {
        return h == (kQueueBase | 1);
    }
    static bool is_event(uint64_t h) {
        return h >= kEventBase && h < kEventBase + 1024 * 16;
    }

    // ── Looper registry (thunk API) ────────────────────────────────────
    // One looper per guest thread, keyed by CPU::tid (a monotonic counter,
    // never reused within a process). Loopers live until process exit;
    // ALooper_acquire/release are not reference-counted.
    static bool is_looper_handle(uint64_t h) {
        return (h & ~0xFFFFFFULL) == kLooperBase && (h & 0xFFFFFF) != 0;
    }
    // ALooper_prepare: the calling thread's looper, created on first use.
    // opts bit 0 = ALOOPER_PREPARE_ALLOW_NON_CALLBACKS.
    uint64_t looper_prepare(int tid, int opts);
    // ALooper_forThread: the calling thread's looper, or 0.
    uint64_t looper_for_thread(int tid);
    // ALooper_addFd (AOSP Looper::addFd rules): returns 1, or -1 for a bad
    // looper/fd, a NULL callback on a looper without ALLOW_NON_CALLBACKS,
    // or a NULL callback with ident < 0.
    int looper_add_fd(uint64_t looper, int fd, int ident, int events,
                      uint64_t callback /*guest fn*/, void* data);
    int looper_remove_fd(uint64_t looper, int fd);
    // ALooper_wake: unblock a poll in progress on that looper.
    void looper_wake(uint64_t looper);
    // ALooper_pollOnce/pollAll on the calling thread's looper
    // (ALOOPER_POLL_ERROR when it has none). Returns ident >= 0 and fills
    // out_fd/out_events/out_data, or a negative ALOOPER_POLL_* code.
    // Callbacks (fd, input queue, choreographer) run via the runner;
    // pollOnce then reports ALOOPER_POLL_CALLBACK (-2) and pollAll keeps
    // waiting. A callback returning 0 unregisters its fd.
    int looper_poll(arm64emu::CPU& cpu, int timeout_ms, int* out_fd, int* out_events,
                     void** out_data, bool poll_all);

    // ── AChoreographer (thunk API) ─────────────────────────────────────
    // getInstance: the calling thread's choreographer, 0 without a looper.
    uint64_t choreographer_for_thread(int tid);
    // postFrameCallback*: queue `fn(frameTimeNanos, data)` on the
    // choreographer's looper, due after `delay_ns`. Returns false for an
    // unknown handle or NULL fn.
    bool choreographer_post(uint64_t choreographer, uint64_t fn,
                            uint64_t data, int64_t delay_ns);

    // ── ASensorManager (thunk API): a device with no sensors ───────────
    // Guest address of an empty, NULL-terminated ASensorList.
    uint64_t sensor_empty_list();
    // createEventQueue: 0 when the looper is NULL. The queue never has
    // events, so it registers nothing with the looper.
    uint64_t sensor_create_queue(uint64_t looper);
    bool sensor_destroy_queue(uint64_t queue);
    bool sensor_is_queue(uint64_t queue);

    // ── Input queue (thunk API) ────────────────────────────────────────
    // AInputQueue_attachLooper/detachLooper.
    void queue_attach_looper(uint64_t queue, uint64_t looper, int ident,
                             uint64_t callback, void* data);
    void queue_detach_looper(uint64_t queue);
    // AInputQueue_getEvent: pops the next queued event into a free slot
    // and writes its handle to *out_event. Returns 0 on success, a
    // negative errno-style value when the queue is empty.
    // `managed` is the managed launcher's op 3, which also takes the private
    // device events; AInputQueue callers never receive them.
    int queue_get_event(uint64_t queue, uint64_t* out_event, bool managed = false);
    // Pumps the window and takes one queued gamepad connection as an event, leaving every other event queued; false
    // when there is none. The managed launcher takes the pads connected before app code runs into the first device
    // list, as InputManagerService.getInputDeviceIds has them: only later ones are reported as added.
    bool take_gamepad_connection(uint64_t* out_event);
    // AInputQueue_preDispatchEvent: 0 = not consumed.
    int queue_pre_dispatch(uint64_t queue, uint64_t event);
    // AInputQueue_finishEvent.
    void queue_finish_event(uint64_t queue, uint64_t event);

    // ── Event store (getter thunks read these) ─────────────────────────
    // Minimal AInputEvent model. Motion events keep up to 8 pointers.
    struct TouchPointer {
        float x = 0, y = 0, pressure = 1.0f, size = 1.0f;
        int id = 0;
    };
    // What the app's InputManager learns about a connected gamepad: its USB ids, its controller number, whether its triggers
    // are the keys BUTTON_L2 and BUTTON_R2 beside their axes, and whether it can vibrate.
    struct GamepadInfo {
        int32_t vendor = 0, product = 0, controller = 0;
        bool trigger_keys = false, rumbles = false;
    };
    struct InputEvent {
        int32_t type = 0;          // AINPUT_EVENT_TYPE_*
        int32_t device_id = 1;
        int32_t source = 0;        // AINPUT_SOURCE_*
        int32_t action = 0;        // AKEY/AMOTION_EVENT_ACTION_*
        int32_t meta_state = 0;
        int32_t key_code = 0;
        int32_t scan_code = 0;
        int32_t repeat_count = 0;
        int32_t edge_flags = 0;
        int32_t flags = 0;
        // CLOCK_MONOTONIC nanoseconds (System.nanoTime), as the NDK
        // AKeyEvent/AMotionEvent time getters return them.
        int64_t down_time_ns = 0;
        int64_t event_time_ns = 0;
        float x_precision = 1.0f, y_precision = 1.0f;
        TouchPointer pointers[8];
        int32_t pointer_count = 0;
        // EVENT_TYPE_TEXT: BIFROST_WINDOW_TEXT_* kind and its UTF-8 payload.
        uint32_t text_kind = 0;
        uint32_t text_length = 0;
        char text[BIFROST_WINDOW_TEXT_MAX + 1] = {};
        // Joystick motion: the gamepad's axes (BIFROST_GAMEPAD_AXIS_* slots).
        float axes[BIFROST_GAMEPAD_AXIS_COUNT] = {};
        GamepadInfo gamepad;  // EVENT_TYPE_DEVICE: action 1 added / 0 removed; the name is the text payload
    };
    // Private (not an AINPUT_EVENT_TYPE_*): only the managed launcher starts text
    // input, so native activities never see it.
    static constexpr int32_t EVENT_TYPE_TEXT = 0x100;
    // Private: a gamepad connected or removed, for the managed launcher's InputManager. Native activities
    // (AInputQueue) never see it; they learn of devices through the Java InputManager like on Android.
    static constexpr int32_t EVENT_TYPE_DEVICE = 0x101;
    // Private: the host window became visible (action 1) or stopped being visible (0: minimised, hidden or covered).
    // Only the managed launcher takes it, to stop and resume the app's Activities.
    static constexpr int32_t EVENT_TYPE_VISIBILITY = 0x102;
    // Private: the desktop's colour scheme changed (action 1 dark, 0 light). Only the managed launcher takes it, to
    // change the system's night mode and tell the app.
    static constexpr int32_t EVENT_TYPE_THEME = 0x103;
    // Private: the desktop clipboard has new text (action 0, take_clipboard) or a picture (1, read_clipboard_image). Only
    // the managed launcher takes it.
    static constexpr int32_t EVENT_TYPE_CLIPBOARD = 0x104;

 private:
    AndroidSurfaceManager();
    // Resolve a guest event handle to its live slot (nullptr if stale).
    const InputEvent* find_event(uint64_t handle) const;

 public:
    // Field accessors used by the AInputEvent_getType/AKeyEvent_*/
    // AMotionEvent_* getter thunks.
    int32_t event_type(uint64_t h);
    int32_t event_device_id(uint64_t h);
    int32_t event_source(uint64_t h);
    int32_t motion_action(uint64_t h);
    int32_t motion_pointer_count(uint64_t h);
    int32_t motion_pointer_id(uint64_t h, size_t idx);
    float   motion_x(uint64_t h, size_t idx);
    float   motion_y(uint64_t h, size_t idx);
    float   motion_pressure(uint64_t h, size_t idx);
    float   motion_size(uint64_t h, size_t idx);
    float   motion_touch_major(uint64_t h, size_t idx);
    float   motion_touch_minor(uint64_t h, size_t idx);
    int64_t motion_down_time(uint64_t h);
    int64_t motion_event_time(uint64_t h);
    float   motion_axis_value(uint64_t h, int axis, size_t idx);
    int32_t key_action(uint64_t h);
    int32_t key_code(uint64_t h);
    int32_t key_meta_state(uint64_t h);
    int32_t key_repeat_count(uint64_t h);
    int32_t key_scan_code(uint64_t h);
    int32_t key_flags(uint64_t h);
    int64_t key_down_time(uint64_t h);
    int64_t key_event_time(uint64_t h);
    // The text event's kind and UTF-8 payload (NUL-terminated, `out` holds
    // BIFROST_WINDOW_TEXT_MAX + 1 bytes); returns its length, 0 if not a text event.
    uint32_t event_text(uint64_t h, uint32_t& kind, char* out);
    // A joystick motion's axes (BIFROST_GAMEPAD_AXIS_COUNT values); false for any other event.
    bool event_axes(uint64_t h, float* out);
    // What a device event tells about its gamepad, and the name (NUL-terminated, `name` holds BIFROST_WINDOW_TEXT_MAX + 1
    // bytes); returns the name's length, -1 if not a device event.
    int32_t event_device(uint64_t h, GamepadInfo& info, char* name);
    // Runs a connected gamepad's motors, by its Android device id (the backend's rumble_gamepad). Any thread.
    int rumble_gamepad(int32_t device_id, uint8_t strong, uint8_t weak, uint32_t duration_ms);

    // ── Host event pump (driver loop calls this every few ms) ──────────
    // Drains SDL events on the proxy window: translates mouse/touch/
    // keyboard into queued input events, resizes into geometry updates +
    // onNativeWindowResized/onContentRectChanged lifecycle fires (when a
    // CPU is provided), and sets the quit flag on window close.
    // cpu may be nullptr (no lifecycle fires — pure translation).
    void pump_host_events(arm64emu::CPU* cpu);
    bool quit_requested() const { return quit_; }
    void request_quit() { quit_ = true; }

    // Queue one synthetic tap at the client-area center (test hook:
    // BIFROST_ANDROID_TAP=1 makes the driver inject it once after the
    // input queue is delivered — exercises the full input path without
    // a human moving the mouse).
    void inject_test_tap();

 private:
    arm64emu::Memory* mem_ = nullptr;
    GuestRunner runner_;
    FdResolver fd_resolver_;
    FdPublisher fd_publisher_;
    FdCloser fd_closer_;
    void translate_window_event_(const AndroidWindowEvent& event);
    // Applies one host pointer to the current gesture and fills ev with
    // every active pointer, as InputReader does. Requires mu_; false drops it.
    bool translate_touch_(const AndroidWindowEvent& e, int64_t time_ns, InputEvent& ev);
    // Applies one gamepad payload to the registry and fills ev with its Android event. Requires mu_;
    // false drops it (a payload for an unknown device, or a repeated add).
    bool translate_gamepad_(const AndroidWindowGamepad& pad, InputEvent& ev);

    bool window_open_ = false;
    // Pointers of the current gesture in ascending Android id order; key is
    // the window backend's pointer_id. Guarded by mu_.
    struct ActiveTouch {
        int32_t key = 0;
        TouchPointer pointer;
    };
    std::vector<ActiveTouch> touches_;
    int64_t pointer_down_time_ns_ = 0;
    // Connected gamepads, keyed by the backend's device key. Android ids count up from 2 and are never
    // reused (1 is the window's keyboard and touchscreen); controller numbers take the lowest free one
    // from 1, as InputReader assigns them. Guarded by mu_.
    struct Gamepad {
        uint32_t key = 0;
        int32_t device_id = 0, controller = 0;
        float axes[BIFROST_GAMEPAD_AXIS_COUNT] = {};
        bool trigger_keys = false;       // GamepadInfo's
        bool trigger_down[2] = {};       // the left and right one, as last reported
    };
    void queue_trigger_keys_(Gamepad& pad, const float* axes, int64_t time_ns);
    std::vector<Gamepad> gamepads_;
    int32_t next_gamepad_id_ = 2;
    std::unique_ptr<AndroidWindowBackend> window_backend_;
    struct Surface {
        uint64_t identity = 0;
        size_t refs = 1;
        int32_t width = kBaseWidth, height = kBaseHeight, format = kFormatRGBA8888;
        // The layer's frame (its creation size at the corner until SurfaceView geometry moves it), the buffer size its
        // holder asks for, and the buffer state the app set on its native window (the perform hook, op 29): the
        // requested and user sizes (0 when unset) and the transform. EGL draws into requested, else user, else holder
        // size, as Surface::dequeueBuffer sizes buffers. width/height (ANativeWindow_getWidth) stays the holder's
        // size, the queue's default.
        int32_t frame_x = 0, frame_y = 0, frame_w = 0, frame_h = 0;
        int32_t holder_w = 0, holder_h = 0, user_w = 0, user_h = 0, request_w = 0, request_h = 0;
        uint32_t transform = 0;
        bool opaque = false;
        bool offscreen = false;  // create_offscreen_surface: presents without a host window of this process
        int swap_interval = 1;     // of a Vulkan app's swapchain: 0 for MAILBOX, else 1 (Android's libvulkan)
        int64_t present_slot = 0;  // vsync boundary of its last Vulkan present
        std::shared_ptr<VulkanWindow> vulkan;  // closed before the backend; a present in progress holds it too
        std::unique_ptr<AndroidWindowBackend> backend;
    };
    int apply_frame_locked(Surface& surface);
    void close_vulkan_locked(Surface& surface);
    mutable std::mutex surface_mu_;
    std::map<uint64_t, Surface> surfaces_;
    std::map<uint64_t, uint64_t> egl_surfaces_;
    std::map<uint64_t, int64_t> egl_present_slots_;  // EGL surface -> vsync boundary of its last present
    std::map<uint64_t, uint64_t> native_windows_;
    uint64_t surface_handle_ = 0;
    uint64_t next_surface_ = 0;
    bool android_runtime_ = false;
    int32_t width_ = kBaseWidth;
    int32_t height_ = kBaseHeight;
    // The host window's own pixel size, which zero buffer geometry restores
    // (ANativeWindow_setBuffersGeometry): the base until a window opens, then
    // its native buffer, updated by host resizes.
    int32_t natural_width_ = kBaseWidth;
    int32_t natural_height_ = kBaseHeight;
    int32_t format_ = kFormatRGBA8888;

    // ── Activity state (v2) ────────────────────────────────────────────
    std::mutex mu_;
    uint64_t activity_addr_ = 0;      // guest ANativeActivity*
    uint64_t callbacks_addr_ = 0;     // guest ANativeActivityCallbacks*
    uint64_t rect_addr_ = 0;          // guest ARect scratch
    uint64_t strings_addr_ = 0;       // path strings block base
    bool quit_ = false;
    bool tap_injected_ = false;
    std::atomic<bool> text_input_active_{false};
    std::atomic<int64_t> vsync_period_ns_{kDefaultVsyncPeriodNs};  // the display clock (vsync_period_ns)
    int enter_sent_ = 0;  // the key the held Enter was delivered as, 0 when released

    // ── Looper registry ────────────────────────────────────────────────
    struct FdEntry {
        int fd = -1;
        int ident = 0;
        int events = 0;
        uint64_t callback = 0;   // guest fn or 0
        void* data = nullptr;
    };
    struct FrameCallback {
        uint64_t fn = 0;
        uint64_t data = 0;
        int64_t due_ns = 0;      // CLOCK_MONOTONIC
    };
    struct Looper {
        int tid = 0;
        bool allow_non_callbacks = false;
        bool wake = false;
        std::vector<FdEntry> fds;
        std::vector<FrameCallback> frames;
    };
    std::map<uint64_t, Looper> loopers_;     // handle → looper
    std::map<int, uint64_t> thread_loopers_; // tid → handle
    uint64_t next_looper_id_ = 1;
    Looper* find_looper_(uint64_t handle);   // caller holds mu_

    // ── Sensors ────────────────────────────────────────────────────────
    uint64_t sensor_list_addr_ = 0;
    std::map<uint64_t, uint64_t> sensor_queues_;  // queue → looper
    uint64_t next_sensor_queue_ = 1;

    // ── Input queue ────────────────────────────────────────────────────
    struct QueueAttachment {
        uint64_t looper = 0;
        int ident = 0;
        uint64_t callback = 0;
        void* data = nullptr;
    };
    QueueAttachment queue_attach_;
    std::deque<InputEvent> pending_;
    struct Slot { bool used = false; InputEvent ev; };
    Slot slots_[32];
    int32_t last_pump_w_ = -1, last_pump_h_ = -1;
    bool stats_overlay_unsupported_ = false;  // the window backend cannot draw popup layers
    // Clipboard sharing. Everything below clipboard_shared_ is guarded by mu_.
    void pump_clipboard_();
    int read_clipboard_image_now_(std::string& png);
    std::atomic<std::thread::id> window_thread_{};  // the thread that last pumped the window
    std::atomic<bool> clipboard_shared_{false};  // set when the window opens
    std::string clipboard_desktop_;   // the text the desktop and the app last agreed on
    std::string clipboard_incoming_;  // desktop text waiting for take_clipboard
    std::string clipboard_outgoing_;  // the app's copy waiting for the window thread
    bool clipboard_outgoing_image_ = false;  // that copy is a picture
    bool clipboard_has_incoming_ = false, clipboard_has_outgoing_ = false;
    bool clipboard_from_app_ = false;  // the desktop holds what the app put there
    struct ClipboardRead { std::string png; int result = 0; bool done = false; };
    std::vector<std::shared_ptr<ClipboardRead>> clipboard_reads_;  // waiting for the window thread
    std::condition_variable clipboard_read_done_;

    uint64_t alloc_event_slot_(const InputEvent& ev);  // caller holds mu_
};

}  // namespace frost

#endif  // FROST_ANDROID_SURFACE_HPP_
