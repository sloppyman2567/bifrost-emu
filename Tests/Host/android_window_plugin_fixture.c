/* Real host C plugin: failure injection and teardown ordering oracle. */
#define _POSIX_C_SOURCE 200809L
#include "Bifrost/AndroidWindowPlugin.h"
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void record(const char *event) {
    const char *path = getenv("BIFROST_TEST_PLUGIN_LOG");
    if (!path) return;
    FILE *f = fopen(path, "a");
    if (f) { fprintf(f, "%s\n", event); fclose(f); }
}
static int mode(const char *value) {
    const char *selected = getenv("BIFROST_TEST_PLUGIN_MODE");
    return selected && !strcmp(selected, value);
}
struct state {
    void *window; int32_t width, height;
    int text;                 /* text input started by the host */
    unsigned step;            /* next "text-input" script step */
    int64_t text_start_ms;
    const struct text_step *payload;  /* owed to the next poll_text */
    unsigned pad_step;        /* next "gamepad" script step */
    int pad_owed;             /* a payload is owed to poll_gamepad */
};
/* "gamepad" script, one payload per poll: a pad that presses A and moves its stick twice in a row (one batched
 * motion), a payload for a device never added, a second pad, whose triggers are keys too because it isn't Microsoft's, the
 * first one leaving and a third taking its controller number. */
static const bifrost_android_window_gamepad_v2 pad_script[] = {
    {BIFROST_GAMEPAD_ADDED, 5, 0, 0, 0x045e, 0x028e, {0}, "Fixture Pad"},
    {BIFROST_GAMEPAD_BUTTON, 5, 96, 0, 0, 0, {0}, ""},
    {BIFROST_GAMEPAD_AXES, 5, 0, 0, 0, 0, {0.5f, -0.25f, 0, 0, 0, 0, 0, 0}, ""},
    {BIFROST_GAMEPAD_AXES, 5, 0, 0, 0, 0, {0.75f, -0.25f, 0, 0, 1.0f, 0, -1.0f, 0}, ""},
    {BIFROST_GAMEPAD_BUTTON, 5, 96, 1, 0, 0, {0}, ""},
    {BIFROST_GAMEPAD_BUTTON, 9, 96, 0, 0, 0, {0}, ""},
    {BIFROST_GAMEPAD_ADDED, 6, 0, 0, 0, 0, {0}, "Second"},
    {BIFROST_GAMEPAD_AXES, 6, 0, 0, 0, 0, {0, 0, 0, 0, 0.2f, 0, 0, 0}, ""},
    {BIFROST_GAMEPAD_AXES, 6, 0, 0, 0, 0, {0, 0, 0, 0, 0.5f, 0, 0, 0}, ""},
    {BIFROST_GAMEPAD_AXES, 6, 0, 0, 0, 0, {0, 0, 0, 0, 0.2f, 1.0f, 0, 0}, ""},
    {BIFROST_GAMEPAD_AXES, 6, 0, 0, 0, 0, {0}, ""},
    {BIFROST_GAMEPAD_REMOVED, 5, 0, 0, 0, 0, {0}, ""},
    {BIFROST_GAMEPAD_ADDED, 7, 0, 0, 0, 0, {0}, "Third"},
};
/* "text-input" script, one step per 100 ms once the host starts text input:
 * a commit, a composition replaced by a commit, a key (Backspace) and a commit. */
struct text_step { int type; uint32_t kind; const char *utf8; int32_t key, action; };
static const struct text_step text_script[] = {
    {BIFROST_WINDOW_TEXT, BIFROST_WINDOW_TEXT_COMMIT, "h\xc3\xa9llo", 0, 0},
    {BIFROST_WINDOW_TEXT, BIFROST_WINDOW_TEXT_COMPOSING, "ni", 0, 0},
    {BIFROST_WINDOW_TEXT, BIFROST_WINDOW_TEXT_COMMIT, "\xe4\xbd\xa0", 0, 0},
    {BIFROST_WINDOW_KEY, 0, NULL, 67 /* AKEYCODE_DEL */, 0},
    {BIFROST_WINDOW_KEY, 0, NULL, 67, 1},
    {BIFROST_WINDOW_TEXT, BIFROST_WINDOW_TEXT_COMMIT, "!", 0, 0},
};
/* The scripted modes; the bad-* ones corrupt the payload poll_text hands over. */
static int text_mode(void) {
    return mode("text-input") || mode("text-bad-kind") || mode("text-bad-length");
}
static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static int32_t create(void **out) {
    record("create");
    *out = NULL;
    if (mode("create-null")) return 0;
    *out = calloc(1, sizeof(struct state));
    if (!*out) return -ENOMEM;
    return mode("create-fail") ? -EIO : 0;
}
static void destroy(void *instance) { record("destroy"); free(instance); }
static int32_t open_window(void *instance, const char *title, int32_t w, int32_t h) {
    if (!title || w <= 0 || h <= 0) return -EINVAL;
    if (mode("open-fail")) return -EIO;
    ((struct state *)instance)->window = instance;
    record("open");
    return 0;
}
static void close_window(void *instance) {
    struct state *s = instance;
    if (s->window) record("close");
    s->window = NULL;
}
static int32_t resize(void *instance, int32_t w, int32_t h, uint32_t host) {
    struct state *s = instance;
    if (mode("resize-fail")) return -ENOTSUP;
    if (mode("positive-status")) return EIO;
    if (w <= 0 || h <= 0 || host > 1) return -EINVAL;
    s->width = w; s->height = h;
    return 0;
}
static int32_t binding(void *instance, bifrost_android_window_binding_v2 *out) {
    struct state *s = instance;
    /* Write poison before failure: the host must discard the entire pair. */
    *out = (bifrost_android_window_binding_v2){0xbad, (void *)1};
    if (mode("binding-fail") || !s->window) return -ENODEV;
    *out = (bifrost_android_window_binding_v2){
        ((uint64_t)(uint32_t)s->width << 32) | (uint32_t)s->height, s->window};
    return 0;
}
static int32_t set_text_input(void *instance, uint32_t active, int32_t x, int32_t y,
                              int32_t w, int32_t h) {
    struct state *s = instance;
    char line[96];
    snprintf(line, sizeof(line), "text-input %u %d,%d %dx%d", active, x, y, w, h);
    record(line);
    if (mode("text-input-fail")) return -ENOTSUP;
    s->text = active != 0;
    s->step = 0;
    s->text_start_ms = now_ms();
    s->payload = NULL;
    return 0;
}
static int32_t poll_text(void *instance, bifrost_android_window_text_v2 *out) {
    struct state *s = instance;
    *out = (bifrost_android_window_text_v2){0};
    if (!s->payload) return 0;
    out->kind = s->payload->kind;
    out->length = (uint32_t)strlen(s->payload->utf8);
    memcpy(out->utf8, s->payload->utf8, out->length);
    if (mode("text-bad-kind")) out->kind = 9;
    if (mode("text-bad-length")) out->length = BIFROST_WINDOW_TEXT_MAX + 1;
    s->payload = NULL;
    return 1;
}
static int32_t poll_gamepad(void *instance, bifrost_android_window_gamepad_v2 *out) {
    struct state *s = instance;
    *out = (bifrost_android_window_gamepad_v2){0};
    if (!s->pad_owed) return 0;
    s->pad_owed = 0;
    *out = pad_script[s->pad_step - 1];
    if (mode("gamepad-bad-axis")) { out->kind = BIFROST_GAMEPAD_AXES; out->axes[0] = 2.0f; }
    return 1;
}
static int32_t poll_window(void *instance, bifrost_android_window_event_v2 *out) {
    struct state *s = instance;
    *out = (bifrost_android_window_event_v2){0};
    if (mode("gamepad") || mode("gamepad-bad-axis") || mode("no-gamepad")) {
        if (s->pad_step >= sizeof(pad_script) / sizeof(pad_script[0])) return 0;
        s->pad_step++;
        s->pad_owed = 1;
        out->type = BIFROST_WINDOW_GAMEPAD;
        out->time_ms = now_ms();
        return 1;
    }
    /* TEXT before the host started text input is a protocol error. */
    if (mode("text-unsolicited")) { out->type = BIFROST_WINDOW_TEXT; return 1; }
    if (text_mode()) {
        const unsigned count = sizeof(text_script) / sizeof(text_script[0]);
        if (!s->text || s->step >= count || now_ms() - s->text_start_ms < 100 * (int64_t)(s->step + 1))
            return 0;
        const struct text_step *step = &text_script[s->step];
        out->type = step->type;
        out->time_ms = now_ms();
        if (step->type == BIFROST_WINDOW_KEY) { out->key_code = step->key; out->action = step->action; }
        else s->payload = step;
        s->step++;
        return 1;
    }
    if (mode("poll-fail")) { out->type = 99; return -EIO; }
    if (mode("poll-invalid")) { out->type = 99; return 1; }
    if (mode("poll-resize")) { out->type = BIFROST_WINDOW_RESIZE; out->width = 640; out->height = 480; return 1; }
    if (mode("poll-positive")) return 2;
    if (mode("poll-nan")) { out->type = BIFROST_WINDOW_POINTER; out->x = NAN; return 1; }
    if (mode("poll-key-invalid")) { out->type = BIFROST_WINDOW_KEY; out->action = 9; return 1; }
    if (mode("poll-visibility-invalid")) { out->type = BIFROST_WINDOW_VISIBILITY; out->action = 2; return 1; }
    if (mode("poll-theme-invalid")) { out->type = BIFROST_WINDOW_THEME; out->action = 2; return 1; }
    if (mode("poll-theme")) {
        /* dark, then light */
        static unsigned step;
        if (step == 2) { step = 0; return 0; }
        out->type = BIFROST_WINDOW_THEME;
        out->action = step == 0 ? 1 : 0;
        out->time_ms = 3000 + step++;
        return 1;
    }
    if (mode("poll-visibility")) {
        /* hidden, then shown */
        static unsigned step;
        if (step == 2) { step = 0; return 0; }
        out->type = BIFROST_WINDOW_VISIBILITY;
        out->action = step == 0 ? 0 : 1;
        out->time_ms = 2000 + step++;
        return 1;
    }
    if (mode("poll-pointer-down")) {
        out->type = BIFROST_WINDOW_POINTER; out->x = 10; out->y = 20; out->pressure = 1;
        out->time_ms = 1234;
        return 1;
    }
    if (mode("poll-two-fingers")) {
        /* key, action, x, y: two overlapping touches, a hover while touched,
         * a third touch reusing the freed id, then a move for no touch. */
        static const struct { int32_t key, action; float x, y; } script[] = {
            {7, 0, 10, 20}, {9, 0, 30, 40}, {7, 2, 12, 22}, {0, 7, 1, 1}, {7, 1, 12, 22},
            {11, 0, 50, 60}, {9, 1, 30, 40}, {11, 1, 50, 60}, {5, 2, 0, 0},
        };
        static unsigned step;
        if (step == sizeof(script) / sizeof(script[0])) { step = 0; return 0; }
        out->type = BIFROST_WINDOW_POINTER;
        out->pointer_id = script[step].key; out->action = script[step].action;
        out->x = script[step].x; out->y = script[step].y;
        out->pressure = script[step].action == 1 ? 0 : 1;
        out->time_ms = 1000 + step++;
        return 1;
    }
    if (mode("poll-moves")) {
        /* key, action, x, y: two hovers, a touch moved three times, a second touch, a move of each, both lifted. */
        static const struct { int32_t key, action; float x, y; } script[] = {
            {0, 7, 1, 1}, {0, 7, 2, 2}, {7, 0, 10, 20}, {7, 2, 11, 21}, {7, 2, 12, 22}, {7, 2, 13, 23},
            {9, 0, 30, 40}, {7, 2, 14, 24}, {9, 2, 31, 41}, {9, 1, 31, 41}, {7, 1, 14, 24},
        };
        static unsigned step;
        if (step == sizeof(script) / sizeof(script[0])) { step = 0; return 0; }
        out->type = BIFROST_WINDOW_POINTER;
        out->pointer_id = script[step].key; out->action = script[step].action;
        out->x = script[step].x; out->y = script[step].y;
        out->pressure = script[step].action == 1 || script[step].action == 7 ? 0 : 1;
        out->time_ms = 1000 + step++;
        return 1;
    }
    return 0;
}
static int32_t show_popup(void *instance, uint32_t id, int32_t x, int32_t y, int32_t w, int32_t h,
                          const uint32_t *argb) {
    (void)instance;
    char line[96];
    snprintf(line, sizeof(line), "popup %u %d,%d %dx%d %08x", id, x, y, w, h, argb[0]);
    record(line);
    return 0;
}
static void remove_popup(void *instance, uint32_t id) {
    (void)instance;
    char line[32];
    snprintf(line, sizeof(line), "unpopup %u", id);
    record(line);
}
#ifndef BIFROST_TEST_NO_ENTRY
static int32_t set_task_visible(void *instance, uint32_t visible) {
    (void)instance;
    if (visible > 1) return -EINVAL;
    record(visible ? "task-show" : "task-hide");
    return 0;
}
static int32_t set_cursor(void *instance, int32_t cursor) {
    (void)instance;
    if (cursor < 0 || cursor >= BIFROST_WINDOW_CURSOR_COUNT) return -EINVAL;
    if (mode("cursor-fail")) return -EIO;
    char line[32];
    snprintf(line, sizeof(line), "cursor %d", cursor);
    record(line);
    return 0;
}
static int32_t set_awake(void *instance, int32_t reason) {
    (void)instance;
    char line[32];
    snprintf(line, sizeof(line), "awake %d", reason);
    record(line);
    return 0;
}
static int32_t poll_clipboard(void *instance, const char **utf8, uint32_t *length) {
    (void)instance;
    if (mode("clipboard")) { *utf8 = "from plugin"; *length = 11; return 1; }
    if (mode("clipboard-nul")) { *utf8 = "a\0b"; *length = 3; return 1; }
    return 0;
}
static int32_t set_clipboard(void *instance, const char *utf8, uint32_t length) {
    (void)instance;
    char line[64];
    snprintf(line, sizeof(line), "clipboard %u %s", length, utf8);
    record(line);
    return 0;
}
/* The desktop's picture in the "clipboard-picture" mode: 1x1, opaque 336699. */
static const unsigned char picture[] = {
    0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00,
    0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x00, 0x00, 0x00, 0x90, 0x77, 0x53, 0xde, 0x00, 0x00, 0x00, 0x0c, 0x49,
    0x44, 0x41, 0x54, 0x78, 0xda, 0x63, 0x30, 0x4e, 0x9b, 0x09, 0x00, 0x02, 0x02, 0x01, 0x33, 0x68, 0x7a, 0x31, 0xf8,
    0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82};
static int32_t clipboard_image_offered(void *instance) {
    static int told;
    (void)instance;
    return mode("clipboard-picture") && !told++;
}
static int32_t read_clipboard_image(void *instance, const void **png, uint32_t *length) {
    (void)instance;
    if (mode("clipboard-picture-empty")) return 0;
    if (!mode("clipboard-picture")) return -ENOENT;
    record("picture-read");
    *png = picture; *length = sizeof(picture);
    return 0;
}
static int32_t set_clipboard_image(void *instance, const void *png, uint32_t length) {
    (void)instance;
    char line[64];
    snprintf(line, sizeof(line), "picture %s", length > 8 && !memcmp(png, picture, 8) ? "png" : "other");
    record(line);
    return 0;
}
/* Every pad but the second one of pad_script has motors. */
static int32_t rumble_gamepad(void *instance, uint32_t device, uint32_t strong, uint32_t weak, uint32_t duration_ms) {
    (void)instance;
    if (device == 6) return -ENOTSUP;
    char line[64];
    snprintf(line, sizeof(line), "rumble %u %u %u %u", device, strong, weak, duration_ms);
    if (strong || weak) record(line);
    return 0;
}
const bifrost_android_window_plugin_v2 *bifrost_android_window_plugin_get_api(uint32_t host_abi) {
    static bifrost_android_window_plugin_v2 api;
    if (host_abi != BIFROST_ANDROID_WINDOW_ABI_V2 || mode("null-api")) return NULL;
    api = (bifrost_android_window_plugin_v2){2, sizeof(api), "c-fixture",
        create, destroy, open_window, close_window, resize, binding, poll_window,
        show_popup, remove_popup, set_text_input, poll_text, set_task_visible, set_cursor, poll_gamepad,
        poll_clipboard, set_clipboard, clipboard_image_offered, read_clipboard_image, set_clipboard_image,
        rumble_gamepad, set_awake};
    // Everything but staying awake (before set_awake was appended).
    if (mode("no-awake")) api.struct_size = offsetof(bifrost_android_window_plugin_v2, set_awake);
    // Everything but the motors (before rumble_gamepad was appended).
    if (mode("no-rumble")) api.struct_size = offsetof(bifrost_android_window_plugin_v2, rumble_gamepad);
    // The clipboard's text without its picture (before clipboard_image_offered was appended).
    if (mode("no-picture")) api.struct_size = offsetof(bifrost_android_window_plugin_v2, clipboard_image_offered);
    // Everything but the clipboard (before poll_clipboard was appended).
    if (mode("no-clipboard")) api.struct_size = offsetof(bifrost_android_window_plugin_v2, poll_clipboard);
    // Everything but gamepads (before poll_gamepad was appended).
    if (mode("no-gamepad")) api.struct_size = offsetof(bifrost_android_window_plugin_v2, poll_gamepad);
    // A descriptor from before the optional popup callbacks were appended.
    if (mode("old-size")) api.struct_size = BIFROST_ANDROID_WINDOW_PLUGIN_V2_MIN_SIZE;
    // Popups but no text input (before those callbacks were appended).
    if (mode("no-text")) api.struct_size = offsetof(bifrost_android_window_plugin_v2, set_text_input);
    // Everything but the pointer shape (before set_cursor was appended).
    if (mode("no-cursor")) api.struct_size = offsetof(bifrost_android_window_plugin_v2, set_cursor);
    if (mode("bad-version")) api.abi_version = 99;
    if (mode("legacy-version")) api.abi_version = 1;
    if (mode("bad-size")) api.struct_size = 8;
    if (mode("missing-callback")) api.close = NULL;
    if (mode("empty-name")) api.name = "";
    return &api;
}
#endif
__attribute__((destructor)) static void unload(void) { record("unload"); }
