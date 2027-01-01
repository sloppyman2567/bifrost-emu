#ifndef BIFROST_ANDROID_WINDOW_PLUGIN_H
#define BIFROST_ANDROID_WINDOW_PLUGIN_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Trusted host ABI. No SDL/C++ objects, guest pointers, Memory or CPU cross
 * this boundary. Callbacks run on the display thread, must not throw/reenter.
 * Status returns 0 or negative errno; poll returns 1, 0 or negative errno. */
#define BIFROST_ANDROID_WINDOW_ABI_V2 2u
#define BIFROST_ANDROID_WINDOW_PLUGIN_ENTRY "bifrost_android_window_plugin_get_api"
typedef struct bifrost_android_window_binding_v2 {
    uint64_t window; /* Native EGL window token, zero means unavailable. */
    void *display;   /* Matching native EGL display from the same connection. */
} bifrost_android_window_binding_v2;
enum bifrost_android_window_event_type {
    BIFROST_WINDOW_CLOSE = 1, BIFROST_WINDOW_RESIZE = 2,
    BIFROST_WINDOW_KEY = 3, BIFROST_WINDOW_POINTER = 4,
    /* Only after set_text_input(active=1): one text payload is ready for
     * poll_text, in order with the surrounding key and pointer events. */
    BIFROST_WINDOW_TEXT = 5,
    /* Only from a plugin with poll_gamepad: one gamepad payload is ready for
     * poll_gamepad, in order with the surrounding events. */
    BIFROST_WINDOW_GAMEPAD = 6,
    /* The window became visible (action 1) or stopped being visible (action 0:
     * minimised, hidden or fully covered, whatever the host reports). Sent only
     * when the state changes, so a window that opens visible sends nothing. */
    BIFROST_WINDOW_VISIBILITY = 7,
    /* The desktop's colour scheme changed: action 1 dark, 0 light. Sent only when it changes (a host that cannot tell
     * sends nothing); the scheme at the start comes from the backend's system_theme(), not from an event. */
    BIFROST_WINDOW_THEME = 8,
    /* A mouse wheel step for an app that scrolls with it (ACTION_SCROLL): the cursor in x and y, the step in scroll_x and
     * scroll_y (AXIS_HSCROLL and AXIS_VSCROLL: one notch is 1, right and up are positive). */
    BIFROST_WINDOW_SCROLL = 9
};
enum bifrost_android_window_text_kind {
    BIFROST_WINDOW_TEXT_COMMIT = 1,   /* text the editor keeps (replaces any composition) */
    BIFROST_WINDOW_TEXT_COMPOSING = 2 /* the composition in progress; empty clears it */
};
#define BIFROST_WINDOW_TEXT_MAX 255u
/* The longest desktop clipboard text carried either way (poll_clipboard, set_clipboard). */
#define BIFROST_WINDOW_CLIPBOARD_MAX (256u * 1024u)
/* The largest picture (a PNG) carried either way (read_clipboard_image, set_clipboard_image). */
#define BIFROST_WINDOW_CLIPBOARD_IMAGE_MAX (64u * 1024u * 1024u)
/* Reasons for set_awake: a game is running, or the app asked to keep the
 * screen on (a video, for example). */
enum bifrost_android_window_awake {
    BIFROST_WINDOW_AWAKE_NO = 0, BIFROST_WINDOW_AWAKE_GAME = 1, BIFROST_WINDOW_AWAKE_SCREEN_ON = 2,
    BIFROST_WINDOW_AWAKE_COUNT
};
/* Pointer shapes for set_cursor: the nearest of the host toolkit's own system
 * cursors; an app's own bitmap cursor is not carried. */
enum bifrost_android_window_cursor {
    BIFROST_WINDOW_CURSOR_DEFAULT = 0, /* the arrow */
    BIFROST_WINDOW_CURSOR_HIDDEN = 1,
    BIFROST_WINDOW_CURSOR_TEXT = 2,
    BIFROST_WINDOW_CURSOR_POINTER = 3, /* the hand over a link */
    BIFROST_WINDOW_CURSOR_WAIT = 4,
    BIFROST_WINDOW_CURSOR_CROSSHAIR = 5,
    BIFROST_WINDOW_CURSOR_MOVE = 6,
    BIFROST_WINDOW_CURSOR_NOT_ALLOWED = 7,
    BIFROST_WINDOW_CURSOR_EW_RESIZE = 8,
    BIFROST_WINDOW_CURSOR_NS_RESIZE = 9,
    BIFROST_WINDOW_CURSOR_NESW_RESIZE = 10,
    BIFROST_WINDOW_CURSOR_NWSE_RESIZE = 11,
    BIFROST_WINDOW_CURSOR_COUNT = 12
};
/* Gamepads in Android terms (an Xbox 360 pad's Vendor_045e_Product_028e.kl,
 * android-15.0.0_r1): face, shoulder, stick, Start/Select/Mode buttons are
 * BUTTON_* key codes; sticks, triggers and the d-pad are axes. */
enum bifrost_android_window_gamepad_kind {
    BIFROST_GAMEPAD_ADDED = 1,   /* device connected: name, vendor, product */
    BIFROST_GAMEPAD_REMOVED = 2, /* device gone; its device key may be reused */
    BIFROST_GAMEPAD_BUTTON = 3,  /* key_code pressed (action 0) or released (1) */
    BIFROST_GAMEPAD_AXES = 4     /* the device's whole axis state after a change */
};
/* Axis slots: X/Y the left stick, Z/RZ the right stick (-1..1, up and left
 * negative); triggers 0..1; HAT_X/HAT_Y the d-pad (-1, 0 or 1). */
enum bifrost_android_window_gamepad_axis {
    BIFROST_GAMEPAD_AXIS_X = 0, BIFROST_GAMEPAD_AXIS_Y = 1,
    BIFROST_GAMEPAD_AXIS_Z = 2, BIFROST_GAMEPAD_AXIS_RZ = 3,
    BIFROST_GAMEPAD_AXIS_LTRIGGER = 4, BIFROST_GAMEPAD_AXIS_RTRIGGER = 5,
    BIFROST_GAMEPAD_AXIS_HAT_X = 6, BIFROST_GAMEPAD_AXIS_HAT_Y = 7,
    BIFROST_GAMEPAD_AXIS_COUNT = 8
};
#define BIFROST_WINDOW_GAMEPAD_NAME_MAX 127u
typedef struct bifrost_android_window_gamepad_v2 {
    uint32_t kind;   /* bifrost_android_window_gamepad_kind */
    uint32_t device; /* opaque nonzero key, stable while the device is connected */
    int32_t key_code, action; /* BUTTON: Android KEYCODE_BUTTON_*, 0 down / 1 up */
    uint32_t vendor, product; /* ADDED: USB ids, 0 when unknown */
    float axes[BIFROST_GAMEPAD_AXIS_COUNT];          /* AXES */
    char name[BIFROST_WINDOW_GAMEPAD_NAME_MAX + 1u]; /* ADDED: UTF-8, NUL-terminated */
} bifrost_android_window_gamepad_v2;
typedef struct bifrost_android_window_text_v2 {
    uint32_t kind;   /* bifrost_android_window_text_kind */
    uint32_t length; /* UTF-8 bytes in utf8, at most BIFROST_WINDOW_TEXT_MAX */
    char utf8[BIFROST_WINDOW_TEXT_MAX + 1u]; /* valid UTF-8, NUL-terminated */
} bifrost_android_window_text_v2;
/* Input uses Android keycodes/actions/meta bits; pointer coordinates are in
 * surface pixels. One pointer per event; concurrent touches use distinct
 * pointer_id values (opaque keys; the host assigns Android ids). No SDL enums.
 * time_ms is CLOCK_MONOTONIC milliseconds. Zero-initialize unused fields. */
typedef struct bifrost_android_window_event_v2 {
    uint32_t type;
    int32_t width, height;
    int32_t action, key_code, scan_code, meta_state, repeat_count, pointer_id;
    float x, y, pressure;
    int64_t time_ms;
    float scroll_x, scroll_y; /* BIFROST_WINDOW_SCROLL */
} bifrost_android_window_event_v2;
typedef struct bifrost_android_window_plugin_v2 {
    uint32_t abi_version, struct_size; /* Append-only within v2. */
    const char *name; /* Nonempty NUL-terminated, at most 128 bytes. */
    /* Failed create may return a partial instance; host destroys it. */
    int32_t (*create)(void **instance);
    /* Stop/join workers before returning; module can then unload. */
    void (*destroy)(void *instance);
    /* Own or borrow a window internally. Failure leaves it closed. Called
     * once per open/close cycle; initial dimensions are positive pixels. */
    int32_t (*open)(void *instance, const char *title, int32_t width, int32_t height);
    /* Infallible, idempotent. Destroy native wrappers before their window. */
    void (*close)(void *instance);
    /* Failure preserves buffer geometry. resize_host is 0 or 1; false
     * accepts a host resize notification without requesting another resize. */
    int32_t (*resize)(void *instance, int32_t width, int32_t height, uint32_t resize_host);
    /* Pair remains valid until close/destroy, including across resize. */
    int32_t (*binding)(void *instance, bifrost_android_window_binding_v2 *out);
    /* Nonblocking; 1=event, 0=empty, negative errno=failure. */
    int32_t (*poll)(void *instance, bifrost_android_window_event_v2 *out);
    /* Optional: present when struct_size covers both and both are non-null.
     * Framework popup windows (dialogs, menus) drawn by the guest: width x
     * height unpremultiplied 0xAARRGGBB words at window-pixel x/y, above
     * every surface in creation order. Popups never take input; the primary
     * window keeps receiving it. The pixels are valid only during the call.
     * Return -EAGAIN to have the guest retry on its next frame. */
    int32_t (*show_popup)(void *instance, uint32_t id, int32_t x, int32_t y,
                          int32_t width, int32_t height, const uint32_t *argb);
    void (*remove_popup)(void *instance, uint32_t id);
    /* Optional: present when struct_size covers both and both are non-null.
     * Desktop text input for the focused editor. active=1 starts the host's
     * input method (layouts, dead keys, composition) and the window then
     * reports BIFROST_WINDOW_TEXT; active=0 stops it. x/y/width/height are
     * the composition anchor in window pixels (ignored when stopping).
     * Key events keep arriving either way. */
    int32_t (*set_text_input)(void *instance, uint32_t active, int32_t x, int32_t y,
                              int32_t width, int32_t height);
    /* Nonblocking; 1=payload, 0=none, negative errno=failure. Called once per
     * BIFROST_WINDOW_TEXT event. */
    int32_t (*poll_text)(void *instance, bifrost_android_window_text_v2 *out);
    /* Optional task visibility. 0=success, negative errno=failure. Hiding
     * preserves the window and its surfaces; showing may request focus. */
    int32_t (*set_task_visible)(void *instance, uint32_t visible);
    /* Optional. The pointer shape over the window's surfaces, a
     * bifrost_android_window_cursor value (anything else is -EINVAL). The host
     * sends it only when the shape changes. 0=success, negative errno=failure. */
    int32_t (*set_cursor)(void *instance, int32_t cursor);
    /* Optional. Nonblocking; 1=payload, 0=none, negative errno=failure.
     * Called once per BIFROST_WINDOW_GAMEPAD event. A connected device is
     * ADDED before its first BUTTON or AXES; while the window has no focus the
     * plugin reports nothing for it, and releases held buttons and centers
     * axes when focus goes. */
    int32_t (*poll_gamepad)(void *instance, bifrost_android_window_gamepad_v2 *out);
    /* Optional: present when struct_size covers both and both are non-null.
     * The desktop clipboard's plain text (UTF-8), only while the window has
     * keyboard focus. poll_clipboard is nonblocking apart from reading the
     * owner's data: 1 = the clipboard may have changed (the window gained
     * focus, or another client set it) and utf8/length hold its text, valid
     * until the next call into the plugin; 0 = nothing to report; negative
     * errno = failure. An empty clipboard, text with a NUL and text over
     * BIFROST_WINDOW_CLIPBOARD_MAX bytes are not reported. set_clipboard
     * replaces the text (length 0 clears it; utf8 is NUL-terminated):
     * 0, -EACCES without focus, or another negative errno. */
    int32_t (*poll_clipboard)(void *instance, const char **utf8, uint32_t *length);
    int32_t (*set_clipboard)(void *instance, const char *utf8, uint32_t length);
    /* Optional: present when struct_size covers all three and all are non-null.
     * The desktop clipboard's picture, a PNG, under the text's focus rule.
     * clipboard_image_offered: 1 once after a poll_clipboard call that found
     * another program's picture and no text, else 0; nothing is read for it.
     * read_clipboard_image: the picture there now, which may wait for the
     * program that has it; 0 and png/length, valid until the next call into
     * the plugin, -ENOENT without one, or another negative errno.
     * set_clipboard_image replaces the clipboard with a copy of the bytes:
     * 0, -EACCES without focus, or another negative errno. */
    int32_t (*clipboard_image_offered)(void *instance);
    int32_t (*read_clipboard_image)(void *instance, const void **png, uint32_t *length);
    int32_t (*set_clipboard_image)(void *instance, const void *png, uint32_t length);
    /* Optional. Runs a connected gamepad's motors: strong is the low-frequency
     * (left) one, weak the high-frequency (right) one, each 0 (off) to 255, for
     * duration_ms (never 0 with a motor on) or until the next call. Both 0 stops
     * them, and is how the host asks whether an ADDED device can vibrate. Called
     * from any thread, also while another call runs. The plugin itself stops the
     * motors when the window closes or loses focus. 0=success, -ENOTSUP for a
     * device without motors, -ENODEV for one that is not connected, -EACCES for
     * a motor on without focus, or another negative errno. */
    int32_t (*rumble_gamepad)(void *instance, uint32_t device, uint32_t strong, uint32_t weak,
                              uint32_t duration_ms);
    /* Optional. Whether the desktop's screen must stay on, and why: a
     * bifrost_android_window_awake value (anything else is -EINVAL). A window
     * opens with BIFROST_WINDOW_AWAKE_NO, and the host sends changes only.
     * 0=success, negative errno=failure. */
    int32_t (*set_awake)(void *instance, int32_t reason);
} bifrost_android_window_plugin_v2;
/* Smallest valid v2 descriptor: every required callback, no optional ones. */
#define BIFROST_ANDROID_WINDOW_PLUGIN_V2_MIN_SIZE \
    offsetof(bifrost_android_window_plugin_v2, show_popup)
/* Immutable descriptor lives until module unload. V1 is incompatible and
 * deliberately rejected: an SDL2 pointer cannot become a native/v2 window. */
typedef const bifrost_android_window_plugin_v2 *
    (*bifrost_android_window_plugin_get_api_fn)(uint32_t host_abi);
const bifrost_android_window_plugin_v2 *bifrost_android_window_plugin_get_api(uint32_t host_abi);
#ifdef __cplusplus
}
#endif
#endif
