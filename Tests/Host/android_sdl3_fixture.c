/* SDL3 DSO oracle, built against real public headers; no compositor needed. */
#define _DEFAULT_SOURCE  /* setenv */
/* Its list of types gained a const between SDL 3.2 and 3.4; the fixture defines it below for either header. */
#define SDL_SetClipboardData declared_SDL_SetClipboardData
#include <SDL3/SDL.h>
#undef SDL_SetClipboardData
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* Pixel size doubles only for high-density windows, as on a 2x Wayland output. */
struct fake_window { int width, height, scale; unsigned id; char title[512]; };
const char *SDL_GetWindowTitle(SDL_Window *window) { return ((struct fake_window *)window)->title; }
bool SDL_SetWindowTitle(SDL_Window *window, const char *title) {
    snprintf(((struct fake_window *)window)->title, 512, "%s", title);
    return true;
}
bool SDL_GetWindowPosition(SDL_Window *window, int *x, int *y) {
    (void)window; *x = 0; *y = 0; return true;
}
static void record(const char *event);
static bool fake_fullscreen, fake_maximized;
bool SDL_SetWindowFullscreen(SDL_Window *window, bool fullscreen) {
    (void)window;
    fake_fullscreen = fullscreen;
    record(fullscreen ? "fullscreen-on" : "fullscreen-off");
    return true;
}
/* BIFROST_TEST_SDL_WINDOW_FLAGS lists the state flags the window has: minimized, hidden, occluded, maximized, fullscreen
   (also what SDL_SetWindowFullscreen and a maximised window set). */
SDL_WindowFlags SDL_GetWindowFlags(SDL_Window *window) {
    (void)window;
    const char *state = getenv("BIFROST_TEST_SDL_WINDOW_FLAGS");
    SDL_WindowFlags flags = state && strstr(state, "unfocused") ? 0 : SDL_WINDOW_INPUT_FOCUS;
    if (state && strstr(state, "minimized")) flags |= SDL_WINDOW_MINIMIZED;
    if (state && strstr(state, "hidden")) flags |= SDL_WINDOW_HIDDEN;
    if (state && strstr(state, "occluded")) flags |= SDL_WINDOW_OCCLUDED;
    if (fake_maximized || (state && strstr(state, "maximized"))) flags |= SDL_WINDOW_MAXIMIZED;
    if (fake_fullscreen || (state && strstr(state, "fullscreen"))) flags |= SDL_WINDOW_FULLSCREEN;
    return flags;
}
/* BIFROST_TEST_SDL_CLIPBOARD is the desktop clipboard's text; a copy is logged as "copy TEXT". */
char *SDL_GetClipboardText(void) {
    const char *text = getenv("BIFROST_TEST_SDL_CLIPBOARD");
    const size_t size = strlen(text ? text : "") + 1;
    char *copy = malloc(size);
    if (copy) memcpy(copy, text ? text : "", size);
    return copy;
}
bool SDL_SetClipboardText(const char *text) {
    char line[256];
    snprintf(line, sizeof(line), "copy %s", text);
    record(line);
    return true;
}
/* BIFROST_TEST_SDL_PICTURE is the desktop clipboard's picture; a copied one is logged as "picture BYTES", then its release. */
static SDL_ClipboardCleanupCallback picture_cleanup;
static void *picture_userdata;
bool SDL_HasClipboardData(const char *type) { return getenv("BIFROST_TEST_SDL_PICTURE") && !strcmp(type, "image/png"); }
void *SDL_GetClipboardData(const char *type, size_t *size) {
    const char *picture = SDL_HasClipboardData(type) ? getenv("BIFROST_TEST_SDL_PICTURE") : NULL;
    *size = picture ? strlen(picture) : 0;
    void *copy = picture ? malloc(*size) : NULL;
    if (copy) memcpy(copy, picture, *size);
    return copy;
}
bool SDL_SetClipboardData(SDL_ClipboardDataCallback data, SDL_ClipboardCleanupCallback cleanup, void *userdata,
                          const char *const *types, size_t count) {
    char line[256];
    size_t size = 0, other = 1;
    if (picture_cleanup) picture_cleanup(picture_userdata);
    picture_cleanup = cleanup; picture_userdata = userdata;
    const char *bytes = count == 1 ? data(userdata, types[0], &size) : NULL;
    snprintf(line, sizeof(line), "picture %s %.*s", count ? types[0] : "", (int)size, bytes ? bytes : "");
    record(line);
    return !data(userdata, "text/plain", &other) && !other;
}
void SDL_free(void *memory) { free(memory); }
/* BIFROST_TEST_SDL_THEME is the desktop's colour scheme: dark, unknown, or (unset) light. */
const char *SDL_GetCurrentVideoDriver(void) { return "wayland"; }
SDL_SystemTheme SDL_GetSystemTheme(void) {
    const char *theme = getenv("BIFROST_TEST_SDL_THEME");
    if (theme && !strcmp(theme, "dark")) return SDL_SYSTEM_THEME_DARK;
    if (theme && !strcmp(theme, "unknown")) return SDL_SYSTEM_THEME_UNKNOWN;
    return SDL_SYSTEM_THEME_LIGHT;
}
SDL_DisplayID SDL_GetDisplayForWindow(SDL_Window *window) { return window ? 1 : 0; }
bool SDL_GetDisplayBounds(SDL_DisplayID display, SDL_Rect *bounds) {
    if (display != 1 || !bounds) return false;
    *bounds = (SDL_Rect){0, 0, 1920, 1080}; return true;
}
/* BIFROST_TEST_SDL_REFRESH is display 1's refresh rate in hertz; unset, SDL does not know it (0). */
const SDL_DisplayMode *SDL_GetCurrentDisplayMode(SDL_DisplayID display) {
    static SDL_DisplayMode mode;
    if (display != 1) return NULL;
    const char *rate = getenv("BIFROST_TEST_SDL_REFRESH");
    mode = (SDL_DisplayMode){.displayID = 1, .w = 1920, .h = 1080, .refresh_rate = rate ? (float)atof(rate) : 0.0f};
    return &mode;
}
static struct fake_window *windows[16];
/* Required loader exports added by task visibility and host text input. */
bool SDL_HideWindow(SDL_Window *window) { return window != NULL; }
bool SDL_ShowWindow(SDL_Window *window) { return window != NULL; }
bool SDL_RaiseWindow(SDL_Window *window) { return window != NULL; }
SDL_Environment *SDL_GetEnvironment(void) { return NULL; }
bool SDL_SetEnvironmentVariable(SDL_Environment *environment, const char *name, const char *value, bool overwrite) {
    (void)environment;
    return !setenv(name, value, overwrite);
}
bool SDL_RestoreWindow(SDL_Window *window) { return window != NULL; }
Uint64 SDL_GetTicksNS(void) { return 123000000; }
bool SDL_StartTextInput(SDL_Window *window) { return window != NULL; }
bool SDL_StopTextInput(SDL_Window *window) { return window != NULL; }
bool SDL_SetTextInputArea(SDL_Window *window, const SDL_Rect *rect, int cursor) {
    (void)cursor; return window != NULL && rect != NULL;
}
int SDL_PeepEvents(SDL_Event *events, int count, SDL_EventAction action, Uint32 min, Uint32 max) {
    (void)events; (void)count; (void)action; (void)min; (void)max; return 0;
}
SDL_Keymod SDL_GetModState(void) {
    return (getenv("BIFROST_TEST_SDL_SHIFT") ? SDL_KMOD_LSHIFT : SDL_KMOD_NONE) | (getenv("BIFROST_TEST_SDL_CTRL") ? SDL_KMOD_LCTRL : SDL_KMOD_NONE);
}
bool SDL_PushEvent(SDL_Event *event) { return event != NULL; }
bool SDL_AddEventWatch(SDL_EventFilter filter, void *userdata) { (void)filter; (void)userdata; return true; }
void SDL_RemoveEventWatch(SDL_EventFilter filter, void *userdata) { (void)filter; (void)userdata; }
void SDL_SetX11EventHook(SDL_X11EventHook callback, void *userdata) { (void)callback; (void)userdata; }
SDL_Scancode SDL_GetScancodeFromName(const char *name) { (void)name; return SDL_SCANCODE_UNKNOWN; }
SDL_Keycode SDL_GetKeyFromScancode(SDL_Scancode code, SDL_Keymod mods, bool event) {
    (void)code; (void)mods; (void)event; return SDLK_UNKNOWN;
}
static void record(const char *event) {
    const char *path = getenv("BIFROST_TEST_WL_LOG");
    FILE *file = path ? fopen(path, "a") : NULL;
    if (file) { fprintf(file, "%s\n", event); fclose(file); }
}
/* The application name is logged where SDL would hand it to the desktop: each subsystem's start and each request to keep the
 * screen on, while it is set. */
static char app_name[64], awake_reason[64];
static bool allow_screensaver, kept_on;
bool SDL_SetHint(const char *name, const char *value) {
    if (!strcmp(name, SDL_HINT_APP_NAME)) snprintf(app_name, sizeof(app_name), "app-name %s", value);
    if (!strcmp(name, SDL_HINT_SCREENSAVER_INHIBIT_ACTIVITY_NAME)) snprintf(awake_reason, sizeof(awake_reason), "awake %s", value);
    if (!strcmp(name, SDL_HINT_VIDEO_ALLOW_SCREENSAVER)) allow_screensaver = !strcmp(value, "1");
    return true;
}
bool SDL_ResetHint(const char *name) {
    if (!strcmp(name, SDL_HINT_APP_NAME)) app_name[0] = 0;
    return true;
}
bool SDL_InitSubSystem(SDL_InitFlags flags) {
    if (app_name[0]) record(app_name);
    if (flags & SDL_INIT_GAMEPAD) {
        if (getenv("BIFROST_TEST_SDL_GAMEPAD_FAIL")) return false;
        record("gamepad-init");
        return true;
    }
    record("video-init");
    if (!allow_screensaver) record("awake by itself");
    return true;
}
bool SDL_DisableScreenSaver(void) {
    if (kept_on) return true;  /* as SDL: the first request and its reason stay */
    kept_on = true;
    if (app_name[0]) record(app_name);
    record(awake_reason);
    return true;
}
bool SDL_EnableScreenSaver(void) {
    if (kept_on) record("awake-end");
    kept_on = false;
    return true;
}
void SDL_QuitSubSystem(SDL_InitFlags flags) { record(flags & SDL_INIT_GAMEPAD ? "gamepad-quit" : "video-quit"); }
/* One fake pad; open and close are logged with its instance id. */
struct fake_gamepad { SDL_JoystickID id; };
SDL_Gamepad *SDL_OpenGamepad(SDL_JoystickID id) {
    char line[48];
    struct fake_gamepad *pad = malloc(sizeof(*pad));
    pad->id = id;
    snprintf(line, sizeof(line), "gamepad-open %u", (unsigned)id);
    record(line);
    return (SDL_Gamepad *)pad;
}
void SDL_CloseGamepad(SDL_Gamepad *gamepad) {
    char line[48];
    snprintf(line, sizeof(line), "gamepad-close %u", (unsigned)((struct fake_gamepad *)gamepad)->id);
    record(line);
    free(gamepad);
}
/* BIFROST_TEST_SDL_RUMBLE gives the pad motors; each call to them is logged. */
SDL_PropertiesID SDL_GetGamepadProperties(SDL_Gamepad *gamepad) { return ((struct fake_gamepad *)gamepad)->id; }
bool SDL_GetBooleanProperty(SDL_PropertiesID props, const char *name, bool fallback) {
    (void)props;
    return !strcmp(name, SDL_PROP_GAMEPAD_CAP_RUMBLE_BOOLEAN) ? getenv("BIFROST_TEST_SDL_RUMBLE") != NULL : fallback;
}
bool SDL_RumbleGamepad(SDL_Gamepad *gamepad, Uint16 low, Uint16 high, Uint32 duration_ms) {
    char line[64];
    snprintf(line, sizeof(line), "rumble %u %u %u %u", (unsigned)((struct fake_gamepad *)gamepad)->id, low, high, duration_ms);
    record(line);
    return true;
}
const char *SDL_GetGamepadName(SDL_Gamepad *gamepad) { (void)gamepad; return "Fake Pad"; }
Uint16 SDL_GetGamepadVendor(SDL_Gamepad *gamepad) { (void)gamepad; return 0x28de; }
Uint16 SDL_GetGamepadProduct(SDL_Gamepad *gamepad) { (void)gamepad; return 0x1304; }
const char *SDL_GetError(void) { return "injected SDL3 failure"; }
/* System cursors: each call is logged with the SDL cursor id, so a test sees exactly what the backend asked for. */
struct fake_cursor { int id; };
SDL_Cursor *SDL_CreateSystemCursor(SDL_SystemCursor id) {
    char line[48];
    struct fake_cursor *cursor = malloc(sizeof(*cursor));
    cursor->id = (int)id;
    snprintf(line, sizeof(line), "cursor-create %d", cursor->id);
    record(line);
    return (SDL_Cursor *)cursor;
}
bool SDL_SetCursor(SDL_Cursor *cursor) {
    char line[48];
    snprintf(line, sizeof(line), "cursor-set %d", ((struct fake_cursor *)cursor)->id);
    record(line);
    return true;
}
void SDL_DestroyCursor(SDL_Cursor *cursor) {
    char line[48];
    snprintf(line, sizeof(line), "cursor-destroy %d", ((struct fake_cursor *)cursor)->id);
    record(line);
    free(cursor);
}
bool SDL_ShowCursor(void) { record("cursor-show"); return true; }
bool SDL_HideCursor(void) { record("cursor-hide"); return true; }
static int requested_width, requested_height;
/* A compositor keeps a window inside the desktop's work area (e.g. below a panel). */
static void clamp_to_work_area(int *width, int *height) {
    const char *area = getenv("BIFROST_TEST_SDL_WORK_AREA");
    int area_w = 0, area_h = 0;
    if (area && sscanf(area, "%dx%d", &area_w, &area_h) == 2) {
        if (*width > area_w) *width = area_w;
        if (*height > area_h) *height = area_h;
    }
}
/* BIFROST_TEST_SDL_MAXIMIZED is the size a maximised window gets; without it the compositor refuses to maximise. */
static void maximize(int *width, int *height) {
    const char *size = getenv("BIFROST_TEST_SDL_MAXIMIZED");
    int w = 0, h = 0;
    if (!size || sscanf(size, "%dx%d", &w, &h) != 2) return;
    *width = w; *height = h; fake_maximized = true;
}
static bool external_context, high_density, create_maximized;
SDL_PropertiesID SDL_CreateProperties(void) { external_context = high_density = create_maximized = false; return 100; }
void SDL_DestroyProperties(SDL_PropertiesID props) { (void)props; }
bool SDL_SetStringProperty(SDL_PropertiesID props, const char *name, const char *value) {
    (void)props; (void)name; (void)value; return true;
}
bool SDL_SetNumberProperty(SDL_PropertiesID props, const char *name, Sint64 value) {
    (void)props;
    if (!strcmp(name, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER)) requested_width = value;
    if (!strcmp(name, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER)) requested_height = value;
    return true;
}
bool SDL_SetBooleanProperty(SDL_PropertiesID props, const char *name, bool value) {
    (void)props;
    if (!strcmp(name, SDL_PROP_WINDOW_CREATE_EXTERNAL_GRAPHICS_CONTEXT_BOOLEAN)) external_context = value;
    if (!strcmp(name, SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN)) high_density = value;
    if (!strcmp(name, SDL_PROP_WINDOW_CREATE_MAXIMIZED_BOOLEAN)) create_maximized = value;
    return true;
}
SDL_Window *SDL_CreateWindowWithProperties(SDL_PropertiesID props) {
    (void)props;
    if (!external_context) return NULL;
    int width = requested_width, height = requested_height;
    if (getenv("BIFROST_TEST_SDL_CREATE_FAIL")) return NULL;
    for (unsigned i = 0; i < 16; ++i) if (!windows[i]) {
        struct fake_window *w = calloc(1, sizeof(*w));
        if (!w) return NULL;
        clamp_to_work_area(&width, &height);
        fake_maximized = false;
        if (create_maximized) maximize(&width, &height);
        w->width = width; w->height = height; w->scale = high_density ? 2 : 1;
        w->id = i + 1; windows[i] = w;
        record("window-create"); return (SDL_Window *)w;
    }
    return NULL;
}
void SDL_DestroyWindow(SDL_Window *window) {
    struct fake_window *w = (struct fake_window *)window;
    windows[w->id - 1] = NULL; record("window-destroy"); free(w);
}
SDL_WindowID SDL_GetWindowID(SDL_Window *window) { return ((struct fake_window *)window)->id; }
SDL_PropertiesID SDL_GetWindowProperties(SDL_Window *window) { return SDL_GetWindowID(window); }
void *SDL_GetPointerProperty(SDL_PropertiesID props, const char *name, void *fallback) {
    if (getenv("BIFROST_TEST_SDL_BINDING_FAIL")) return fallback;
    if (!strcmp(name, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER)) return (void *)0x1234;
    if (!strcmp(name, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER)) return (void *)(uintptr_t)(0x5678 + props);
    return fallback;
}
Sint64 SDL_GetNumberProperty(SDL_PropertiesID props, const char *name, Sint64 fallback) {
    (void)props; (void)name; return fallback;
}
bool SDL_SetWindowSize(SDL_Window *window, int width, int height) {
    if (getenv("BIFROST_TEST_SDL_RESIZE_FAIL")) return false;
    struct fake_window *w = (struct fake_window *)window;
    w->width = width; w->height = height; record("host-resize"); return true;
}
bool SDL_MaximizeWindow(SDL_Window *window) {
    struct fake_window *w = (struct fake_window *)window;
    maximize(&w->width, &w->height); record("maximize"); return true;
}
bool SDL_SyncWindow(SDL_Window *window) { (void)window; return true; }
bool SDL_SetWindowAspectRatio(SDL_Window *window, float minimum, float maximum) {
    (void)window; (void)maximum;
    record(minimum > 0.0f ? "aspect-lock" : "aspect-free");
    return getenv("BIFROST_TEST_SDL_ASPECT_FAIL") == NULL;
}
bool SDL_GetWindowSize(SDL_Window *window, int *width, int *height) {
    struct fake_window *w = (struct fake_window *)window;
    *width = w->width; *height = w->height; return true;
}
bool SDL_GetWindowSizeInPixels(SDL_Window *window, int *width, int *height) {
    bool result = SDL_GetWindowSize(window, width, height);
    int scale = ((struct fake_window *)window)->scale;
    *width *= scale; *height *= scale; return result;
}
/* One-shot events for the wheel gestures: a mode "wheel#2" is delivered once, then nothing until it changes.
   The cursor is at (400, 300) in a 800x600 window. */
static char delivered_mode[64];
/* "pad:a,b,c" plays its comma-separated gamepad events once each, in order (pad 7 unless noted). */
static char pad_script[512];
static size_t pad_next;
static bool pad_event(const char *script, SDL_Event *event) {
    if (strcmp(script, pad_script)) { snprintf(pad_script, sizeof(pad_script), "%s", script); pad_next = 0; }
    const char *at = pad_script + 4;
    for (size_t i = 0; i < pad_next && at; ++i) { at = strchr(at, ','); if (at) ++at; }
    if (!at || !*at) return false;
    ++pad_next;
    char token[32];
    size_t length = strcspn(at, ",");
    snprintf(token, sizeof(token), "%.*s", (int)length, at);
    static const struct { const char *name; SDL_GamepadButton button; } buttons[] = {
        {"a", SDL_GAMEPAD_BUTTON_SOUTH}, {"guide", SDL_GAMEPAD_BUTTON_GUIDE},
        {"paddle", SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1}, {"left", SDL_GAMEPAD_BUTTON_DPAD_LEFT},
        {"right", SDL_GAMEPAD_BUTTON_DPAD_RIGHT}, {"unknown", SDL_GAMEPAD_BUTTON_SOUTH},
        {"start", SDL_GAMEPAD_BUTTON_START}, {"select", SDL_GAMEPAD_BUTTON_BACK}, {"x", SDL_GAMEPAD_BUTTON_WEST},
        {"r3", SDL_GAMEPAD_BUTTON_RIGHT_STICK},
    };
    static const struct { const char *name; SDL_GamepadAxis axis; } axes[] = {
        {"leftx", SDL_GAMEPAD_AXIS_LEFTX}, {"lefty", SDL_GAMEPAD_AXIS_LEFTY}, {"lt", SDL_GAMEPAD_AXIS_LEFT_TRIGGER},
    };
    if (!strcmp(token, "added") || !strcmp(token, "removed")) {
        event->type = token[0] == 'a' ? SDL_EVENT_GAMEPAD_ADDED : SDL_EVENT_GAMEPAD_REMOVED;
        event->gdevice.which = 7;
        return true;
    }
    if (!strcmp(token, "mouse-move")) {
        event->type = SDL_EVENT_MOUSE_MOTION; event->motion.windowID = 1;
        event->motion.x = 410; event->motion.y = 310;
        return true;
    }
    if (!strcmp(token, "focus-lost")) {
        event->type = SDL_EVENT_WINDOW_FOCUS_LOST; event->window.windowID = 1;
        return true;
    }
    for (size_t i = 0; i < sizeof(buttons) / sizeof(buttons[0]); ++i) {
        size_t name = strlen(buttons[i].name);
        if (strncmp(token, buttons[i].name, name) || token[name] != '-') continue;
        event->type = !strcmp(token + name, "-down") ? SDL_EVENT_GAMEPAD_BUTTON_DOWN : SDL_EVENT_GAMEPAD_BUTTON_UP;
        event->gbutton.which = !strcmp(buttons[i].name, "unknown") ? 99 : 7;
        event->gbutton.button = (Uint8)buttons[i].button;
        event->gbutton.down = event->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
        return true;
    }
    for (size_t i = 0; i < sizeof(axes) / sizeof(axes[0]); ++i) {
        size_t name = strlen(axes[i].name);
        if (strncmp(token, axes[i].name, name) || token[name] != ':') continue;
        event->type = SDL_EVENT_GAMEPAD_AXIS_MOTION; event->gaxis.which = 7;
        event->gaxis.axis = (Uint8)axes[i].axis; event->gaxis.value = (Sint16)atoi(token + name + 1);
        return true;
    }
    return false;
}
bool SDL_PollEvent(SDL_Event *event) {
    const char *mode = getenv("BIFROST_TEST_SDL_EVENT");
    if (!mode) return false;
    memset(event, 0, sizeof(*event));
    event->common.timestamp = 123000000;
    if (!strncmp(mode, "pad:", 4)) return pad_event(mode, event);
    /* once:NAME#N is delivered a single time, until the mode changes (the number tells repeats apart). */
    if (!strncmp(mode, "once:", 5)) {
        if (!strcmp(mode, delivered_mode)) return false;
        snprintf(delivered_mode, sizeof(delivered_mode), "%s", mode);
        /* Keep the buffer size while changing the desktop units and pixel density. */
        if ((!strncmp(mode + 5, "scale1", 6) || !strncmp(mode + 5, "scale2", 6)) && windows[0]) {
            struct fake_window *w = windows[0];
            int scale = mode[10] - '0';
            w->width = w->width * w->scale / scale; w->height = w->height * w->scale / scale;
            w->scale = scale;
            event->type = scale == 1 ? SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED : SDL_EVENT_WINDOW_RESIZED;
            event->window.windowID = 1;
            if (event->type == SDL_EVENT_WINDOW_RESIZED) {
                event->window.data1 = w->width; event->window.data2 = w->height;
            }
            return true;
        }
        const bool f9 = !strncmp(mode + 5, "f9-", 3);
        const bool f10 = !strncmp(mode + 5, "f10-", 4);
        const bool up = !strncmp(mode + 5, "f11-up", 6) || !strncmp(mode + 5, "f10-up", 6) || !strncmp(mode + 5, "f9-up", 5);
        if (sscanf(mode + 5, "pixels:%dx%d", &event->window.data1, &event->window.data2) == 2) {
            event->type = SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED; event->window.windowID = 1;
            return true;
        }
        if (!strncmp(mode + 5, "close", 5)) {
            event->type = SDL_EVENT_WINDOW_CLOSE_REQUESTED; event->window.windowID = 1;
            return true;
        }
        if (strncmp(mode + 5, "f11", 3) && !f9 && !f10) return false;
        event->type = up ? SDL_EVENT_KEY_UP : SDL_EVENT_KEY_DOWN; event->key.windowID = 1;
        event->key.scancode = f9 ? SDL_SCANCODE_F9 : f10 ? SDL_SCANCODE_F10 : SDL_SCANCODE_F11;
        event->key.raw = f9 ? 67 : 68;
        event->key.mod = !strncmp(mode + 5, "f9-shift", 8) ? SDL_KMOD_LSHIFT : SDL_KMOD_NONE;
        event->key.repeat = !strncmp(mode + 5, "f11-repeat", 10) || !strncmp(mode + 5, "f10-repeat", 10) || !strncmp(mode + 5, "f9-repeat", 9);
        return true;
    }
    /* theme is the event SDL sends when the desktop's colour scheme changed (it names no window). */
    if (!strcmp(mode, "theme")) { event->type = SDL_EVENT_SYSTEM_THEME_CHANGED; return true; }
    /* clipboard: another program set the desktop clipboard; clipboard-own: this one did. */
    if (!strncmp(mode, "clipboard", 9)) {
        event->type = SDL_EVENT_CLIPBOARD_UPDATE; event->clipboard.owner = !strcmp(mode, "clipboard-own");
        return true;
    }
    /* window:NAME is a state event of the window itself, window-other:NAME of another one. */
    if (!strncmp(mode, "window:", 7) || !strncmp(mode, "window-other:", 13)) {
        static const struct { const char *name; SDL_EventType type; } names[] = {
            {"shown", SDL_EVENT_WINDOW_SHOWN}, {"hidden", SDL_EVENT_WINDOW_HIDDEN},
            {"minimized", SDL_EVENT_WINDOW_MINIMIZED}, {"restored", SDL_EVENT_WINDOW_RESTORED},
            {"occluded", SDL_EVENT_WINDOW_OCCLUDED}, {"exposed", SDL_EVENT_WINDOW_EXPOSED},
            {"focus", SDL_EVENT_WINDOW_FOCUS_GAINED},
        };
        const bool other = mode[6] == '-';
        const char *name = strchr(mode, ':') + 1;
        for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
            if (strcmp(name, names[i].name)) continue;
            event->type = names[i].type; event->window.windowID = other ? 99 : 1;
            return true;
        }
        return false;
    }
    if (!strncmp(mode, "gesture-", 8)) {
        if (!strcmp(mode, delivered_mode)) return false;
        snprintf(delivered_mode, sizeof(delivered_mode), "%s", mode);
        const char *what = mode + 8;
        if (!strncmp(what, "wheel", 5)) {
            event->type = SDL_EVENT_MOUSE_WHEEL; event->wheel.windowID = 1;
            event->wheel.mouse_x = 400; event->wheel.mouse_y = 300;
            event->wheel.y = (float)atof(strchr(what, ':') + 1);
            if (!strncmp(what, "wheel-at:", 9) &&
                sscanf(what + 9, "%f,%f,%f,%f", &event->wheel.mouse_x, &event->wheel.mouse_y,
                       &event->wheel.x, &event->wheel.y) != 4) return false;
            if (strstr(what, "flipped")) event->wheel.direction = SDL_MOUSEWHEEL_FLIPPED;
        } else if (!strncmp(what, "middle-down", 11) || !strncmp(what, "middle-up", 9)) {
            event->type = what[7] == 'd' ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
            event->button.windowID = 1; event->button.button = SDL_BUTTON_MIDDLE;
            event->button.x = 400; event->button.y = 300;
        } else if (!strncmp(what, "move", 4)) {
            event->type = SDL_EVENT_MOUSE_MOTION; event->motion.windowID = 1;
            event->motion.x = 410; event->motion.y = 310;
            event->motion.state = strstr(what, "held") ? SDL_BUTTON_MMASK : 0;
        } else if (!strncmp(what, "left-down", 9)) {
            event->type = SDL_EVENT_MOUSE_BUTTON_DOWN; event->button.windowID = 1;
            event->button.button = SDL_BUTTON_LEFT; event->button.x = 10; event->button.y = 20;
        } else if (!strncmp(what, "left-up", 7)) {
            event->type = SDL_EVENT_MOUSE_BUTTON_UP; event->button.windowID = 1;
            event->button.button = SDL_BUTTON_LEFT; event->button.x = 10; event->button.y = 20;
#if SDL_VERSION_ATLEAST(3, 4, 0)
        } else if (!strncmp(what, "pinch", 5)) {
            event->type = SDL_EVENT_PINCH_UPDATE; event->pinch.windowID = 1;
            event->pinch.scale = (float)atof(strchr(what, ':') + 1);
#endif
        } else { return false; }
        return true;
    }
    if (!strcmp(mode, "key")) {
        event->type = SDL_EVENT_KEY_DOWN; event->key.windowID = 1;
        event->key.scancode = SDL_SCANCODE_A; event->key.raw = 30;
        event->key.mod = SDL_KMOD_LSHIFT | SDL_KMOD_LCTRL;
    } else if (!strcmp(mode, "pointer")) {
        event->type = SDL_EVENT_MOUSE_BUTTON_DOWN; event->button.windowID = 1;
        event->button.button = SDL_BUTTON_LEFT; event->button.x = 10; event->button.y = 20;
    } else if (!strcmp(mode, "other-window")) {
        event->type = SDL_EVENT_KEY_DOWN; event->key.windowID = 99;
        event->key.scancode = SDL_SCANCODE_A;
    } else { return false; }
    return true;
}

SDL_Surface *SDL_CreateSurfaceFrom(int width, int height, SDL_PixelFormat format, void *pixels, int pitch) {
    if (width != 128 || height != 128 || format != SDL_PIXELFORMAT_RGBA32 || pitch != width * 4 || !pixels)
        return NULL;
    SDL_Surface *surface = calloc(1, sizeof(*surface));
    surface->w = width; surface->h = height; surface->pixels = pixels;
    return surface;
}
bool SDL_SetWindowIcon(SDL_Window *window, SDL_Surface *icon) {
    if (!window || !icon || !icon->pixels) return false;
    record("window-icon"); return true;
}
void SDL_DestroySurface(SDL_Surface *surface) { free(surface); }
