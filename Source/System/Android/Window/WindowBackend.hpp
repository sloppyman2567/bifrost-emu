#pragma once
#include "Bifrost/AndroidWindowPlugin.h"
#include "System/Graphics/Display/WindowStats.hpp"
#include "System/Android/Window/RgbaRow.hpp"
#include <algorithm>
#include <cerrno>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
namespace frost {
// How a gamepad drives a pointer for touch-only apps (PadCursor), for windows opened from now on: 0 auto (Start and Select
// together turn it on and off), 1 gamepad (never), 2 cursor (on from the start). Unset, a window reads
// BIFROST_ANDROID_CONTROLLER. The name is one of auto, gamepad, cursor; -1 for any other.
void set_pad_cursor_mode(int mode);
int pad_cursor_mode_for_name(const std::string &name);
struct AndroidWindowBinding { uint64_t window = 0; void *display = nullptr; };
// What a Vulkan swapchain on a layer is made from (VulkanWindow.hpp).
struct AndroidVulkanTarget {
  enum class System { None, Wayland, Xlib, Headless /* tests */ };
  System system = System::None;
  void *display = nullptr;  // wl_display* or Display*
  uint64_t window = 0;      // wl_surface* or Window
  // Held while the driver commits the layer's surface, so that no other commit falls between its requests.
  std::mutex *commits = nullptr;
  bool operator==(const AndroidVulkanTarget &) const = default;
};
// One layer's place and buffer, the part of SurfaceControl state the host shows: the frame in window pixels, the
// buffer EGL draws into (scaled to the frame) and the buffer's transform (NATIVE_WINDOW_TRANSFORM_* bits 0-2).
struct AndroidLayerGeometry {
  int32_t x = 0, y = 0, w = 0, h = 0;
  int32_t buffer_w = 0, buffer_h = 0;
  uint32_t transform = 0;
};
using AndroidWindowEvent = bifrost_android_window_event_v2;
using AndroidWindowText = bifrost_android_window_text_v2;
using AndroidWindowGamepad = bifrost_android_window_gamepad_v2;
// Host-only window lifecycle. The backend owns its window and input source.
// Calls run on the display thread. No guest CPU/Memory access or SDL objects.
class AndroidWindowBackend {
public:
  virtual ~AndroidWindowBackend() = default;
  virtual const char *name() const noexcept = 0;
  virtual int open(const char *title, int32_t width, int32_t height) = 0;
  virtual void close() noexcept = 0;
  virtual int resize(int32_t width, int32_t height, bool resize_host) = 0;
  virtual AndroidWindowBinding binding() = 0;
  // The native display alone, for EGL's, without a window to render into.
  virtual void *display() { return binding().display; }
  virtual int poll(AndroidWindowEvent &event) = 0;
  // Additional independently backed layers on the same native display.
  // Unsupported backends fail closed rather than aliasing the primary window.
  virtual std::unique_ptr<AndroidWindowBackend> create_surface(int32_t, int32_t) { return {}; }
  // A window on the same native display that is never shown, for EGL surfaces whose frames leave through an Android
  // BufferQueue (OffscreenWindow.hpp).
  virtual std::unique_ptr<AndroidWindowBackend> create_offscreen(int32_t, int32_t) { return {}; }
  // Pixels for this surface's own backing, below framework window layers.
  virtual int present_pixels(int32_t, int32_t, int32_t, int32_t, const uint32_t*) { return -ENOTSUP; }
  // The same from an Android buffer: premultiplied RGBA, `stride` pixels from row to row, whose alpha an opaque layer ignores.
  // Native backends convert it straight into what the desktop shows: every frame of a browser's GPU process comes this way.
  virtual int present_rgba(int32_t x, int32_t y, int32_t w, int32_t h, const uint32_t *rgba, int32_t stride, bool opaque) {
    std::vector<uint32_t> argb(size_t(w) * size_t(h));
    for (int32_t row = 0; row < h; ++row)
      rgba_row(argb.data() + size_t(row) * w, rgba + size_t(row) * stride, size_t(w), opaque ? 0xFF000000u : 0u);
    return present_pixels(x, y, w, h, argb.data());
  }
  // This surface's frame and buffer: EGL renders buffer_w x buffer_h, turned by the transform and shown scaled to the
  // frame, as SurfaceFlinger shows a SurfaceView's buffer.
  virtual int surface_geometry(const AndroidLayerGeometry &) { return -ENOTSUP; }
  // The layer for a Vulkan swapchain, which from now on commits its buffers: earlier pixels are no longer held for a
  // resize. present_pixels works again once the swapchain and its VkSurfaceKHR are gone.
  virtual AndroidVulkanTarget vulkan_target() { return {}; }
  // Whether eglSwapBuffers with a swap interval waits for the desktop to ask for this surface's next frame. Wayland never asks
  // for a hidden window's, so the wait would only end once it is shown again.
  virtual bool swap_waits_for_desktop() { return false; }
  // Whether the host ignores this surface's alpha (SurfaceControl.OPAQUE). Set before its first binding().
  virtual void set_opaque(bool) {}
  // Restack this surface directly below another surface of the same window
  // (its native layer handle). Layers otherwise stack in creation order.
  virtual uintptr_t layer() const { return 0; }
  virtual int place_below(uintptr_t) { return -ENOTSUP; }
  // The same for a popup below, by its id: 0 if there is none. place_popup_below puts it under a surface or another popup.
  virtual uintptr_t popup_layer(uint32_t) const { return 0; }
  virtual int place_popup_below(uint32_t, uintptr_t) { return -ENOTSUP; }
  // Software-drawn framework windows (dialogs, popup menus), at first above every
  // surface, in creation order. Pixels are unpremultiplied 0xAARRGGBB words
  // at window-pixel x/y. Popups never take host input: the primary window
  // keeps receiving it and the guest routes events to the focused popup.
  virtual int show_popup(uint32_t, int32_t, int32_t, int32_t, int32_t, const uint32_t *) {
    return -ENOTSUP;
  }
  // A nonzero stride in pixels means Android's premultiplied RGBA, otherwise packed straight ARGB.
  // Plugins only accept a whole straight ARGB image. Native backends read the plane directly.
  virtual int update_popup(uint32_t id, int32_t x, int32_t y, int32_t w, int32_t h, const uint32_t *pixels,
                           int32_t cx, int32_t cy, int32_t cw, int32_t ch, int32_t rgba_stride) {
    (void)cx; (void)cy; (void)cw; (void)ch;
    if (!rgba_stride) return show_popup(id, x, y, w, h, pixels);
    std::vector<uint32_t> argb(size_t(w) * h);
    for (int row = 0; row < h; ++row) {
      for (int col = 0; col < w; ++col) {
        const uint32_t p = pixels[size_t(row) * rgba_stride + col], a = p >> 24;
        if (!a) continue;
        auto straight = [a](uint32_t c) { return std::min(255u, ((c & 255) * 255 + a / 2) / a); };
        argb[size_t(row) * w + col] = (a << 24) | (straight(p) << 16) | (straight(p >> 8) << 8) | straight(p >> 16);
      }
    }
    return show_popup(id, x, y, w, h, argb.data());
  }
  virtual void remove_popup(uint32_t) {}
  // The desktop's text input for the focused editor: while active the backend
  // reports BIFROST_WINDOW_TEXT events in order with key events, and each one
  // has a payload for poll_text. The rectangle anchors the composition in
  // window pixels. Key events are unaffected.
  virtual int set_text_input(bool, int32_t, int32_t, int32_t, int32_t) { return -ENOTSUP; }
  virtual int poll_text(AndroidWindowText &text) { text = {}; return 0; }
  // Gamepads: each BIFROST_WINDOW_GAMEPAD event has one payload here (see the plugin ABI).
  virtual int poll_gamepad(AndroidWindowGamepad &pad) { pad = {}; return 0; }
  // A gamepad's strong (low-frequency) and weak motor, each 0..255, for duration_ms or until the next call; both 0 stops them and
  // answers 0 exactly when the pad can vibrate. Any thread. The backend stops them when the window closes or loses focus.
  virtual int rumble_gamepad(uint32_t, uint8_t, uint8_t, uint32_t) { return -ENOTSUP; }
  virtual void set_visible(bool) {}
  // Hide the window, or show it and bring it to the front. `activation` is the token (xdg-activation or X11 startup ID) of the
  // click that asked for it, or empty: without one a desktop may only mark the window.
  virtual int set_task_visible(bool, const std::string & = {}) { return -ENOTSUP; }
  // The pointer shape over the window, a BIFROST_WINDOW_CURSOR_* value (-EINVAL for any other).
  // The host calls it only when the shape changes.
  virtual int set_cursor(int) { return -ENOTSUP; }
  // Keep the desktop's screen on, a BIFROST_WINDOW_AWAKE_* reason. Display thread. A new window lets it turn off.
  virtual int set_awake(int) { return -ENOTSUP; }
  // Whether the mouse wheel scrolls (BIFROST_WINDOW_SCROLL) where the user chose nothing; else it zooms with two fingers.
  virtual void set_wheel_scrolls(bool) {}
  // The desktop clipboard's plain text, only while the window has keyboard focus. poll_clipboard answers 1 with the text
  // once after it may have changed (focus gained, or another client set it), 0 otherwise; text over
  // BIFROST_WINDOW_CLIPBOARD_MAX is not reported. set_clipboard replaces it (empty clears), -EACCES without focus.
  virtual int poll_clipboard(std::string &) { return -ENOTSUP; }
  virtual int set_clipboard(const std::string &) { return -ENOTSUP; }
  // The desktop clipboard's picture, a PNG, under the same focus rule. clipboard_image_offered answers true once after
  // poll_clipboard found a picture of another program and no text, without reading it. read_clipboard_image reads the
  // picture there now (-ENOENT for none) and can wait seconds for the program that has it. set_clipboard_image replaces
  // the clipboard. Window thread only, like the text.
  virtual bool clipboard_image_offered() { return false; }
  virtual int read_clipboard_image(std::string &) { return -ENOTSUP; }
  virtual int set_clipboard_image(std::string) { return -ENOTSUP; }
  // The desktop's colour scheme: 2 dark, 1 light (SDL_SYSTEM_THEME_*), 0 when it cannot tell. Display thread, once the
  // window is open. The managed launcher asks before the app starts and then follows BIFROST_WINDOW_THEME events.
  virtual int system_theme() { return 0; }
  virtual bool window_info(arm64emu::window_stats::WindowInfo &) { return false; }
  // Whether F9, or a controller's Select with a click of the right stick, was pressed since the last call: it starts and ends a
  // benchmark. The app never sees the key or the click.
  enum BenchmarkKey { kNoBenchmarkKey, kBenchmarkKey, kProfileKey };
  virtual BenchmarkKey take_benchmark_key() { return kNoBenchmarkKey; }
  // Whether F10 was pressed since the last call: it shows or hides the performance figures. The app never sees the key.
  virtual bool take_overlay_key() { return false; }
  // An open window's buffer size in host pixels. open() takes the window's
  // size in desktop coordinates; on a scaled display the two differ.
  virtual bool pixel_size(int32_t &, int32_t &) { return false; }
  // Pixel size of the display currently holding the open window: the largest
  // the window can become, Android's windowConfiguration max bounds.
  virtual bool display_pixel_size(int32_t &, int32_t &) { return false; }
  // Refresh rate in hertz of the display currently holding the open window, or
  // 0 when the backend cannot tell (the display clock then runs at 60 Hz).
  virtual double display_refresh_hz() { return 0; }
  // Host pixels per desktop coordinate unit (the display's scale factor).
  virtual double pixel_density() { return 1.0; }
  // An app that cannot be resized (resizeableActivity=false) keeps this pixel
  // size whatever the host window becomes: the window takes any shape (it is not
  // aspect-locked, so a compositor can tile it) and every layer, and input, is
  // scaled to fit and centred (Android scales such an app and letterboxes it
  // rather than resizing it).
  virtual int set_fixed_size(int32_t, int32_t) { return -ENOTSUP; }
  // Managed display orientation: 0 releases the request, 1 portrait, 2 landscape. A fixed-size app's panel turns inside
  // the host window, which is reshaped only by the app's first request (part of opening) or with
  // BIFROST_ANDROID_ROTATION=reshape.
  virtual int set_orientation(int32_t) { return -ENOTSUP; }
  virtual void set_title(const char *) {}
  virtual bool set_icon(const uint8_t *, int32_t, int32_t) { return false; }
};
std::unique_ptr<AndroidWindowBackend> make_sdl_android_window_backend();
// Explicit trusted host path; module lives until close/destroy complete.
std::unique_ptr<AndroidWindowBackend>
load_android_window_backend(const std::string &path, std::string &error);
} // namespace frost
