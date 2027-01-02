#include "System/Android/Window/WindowBackend.hpp"
#include "System/Android/Window/BufferTransform.hpp"
#include "System/Android/Window/OffscreenWindow.hpp"
#include "System/Android/Window/PadCursor.hpp"
#include "System/Android/Window/PanelResolution.hpp"
#include "System/Android/Window/PixelBox.hpp"
#include "System/Android/Window/RememberedSize.hpp"
#include "System/Android/Window/StartPicture.hpp"
#include "System/Android/Window/WaylandEgl.hpp"
#include "System/Android/Window/WheelGestures.hpp"
#include "System/Android/Window/X11Layers.hpp"
#include "System/Core/DebugFlags.hpp"
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <climits>
#include <cmath>
#include <cstring>
#include <utility>
#include <deque>
#include <dlfcn.h>
#include <map>
#include <mutex>
#include <string>
#include <vector>
#if defined(__SSE2__)
#include <emmintrin.h>
#endif
// The wide premultiply loop carries a target attribute and is chosen at run
// time, so the build needs no -mavx2 and a host without it keeps working.
#if (defined(__x86_64__) || defined(__i386__)) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define BIFROST_WINDOW_AVX2 1
#endif
#if defined(BIFROST_USE_SDL3)
#include <SDL3/SDL.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include "Generated/ViewporterClient.h"
#include "Generated/XdgActivationClient.h"
// wayland-scanner's interface tables; this translation unit is their only user.
// C++ ignores WL_PRIVATE's visibility on definitions the header declared.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wattributes"
#include "Generated/ViewporterProtocol.inc"
#include "Generated/XdgActivationProtocol.inc"
#pragma GCC diagnostic pop
#endif
namespace frost {
namespace {
std::atomic<int> g_pad_cursor_mode{-1};  // set_pad_cursor_mode; -1: read BIFROST_ANDROID_CONTROLLER
PadCursorMode current_pad_cursor_mode() {
  int mode = g_pad_cursor_mode.load();
  if (mode < 0) {
    const char *name = std::getenv("BIFROST_ANDROID_CONTROLLER");
    mode = name ? pad_cursor_mode_for_name(name) : 0;
  }
  return mode == 1 ? PadCursorMode::Gamepad : mode == 2 ? PadCursorMode::Cursor : PadCursorMode::Auto;
}
#if defined(BIFROST_USE_SDL3)
// SDL2 guest thunks remain linked to SDL2. Resolve every SDL3 entry through its
// own DSO, as sdl2-compat does, rather than interposing overlapping SDL names.
#define SDL3_FUNCTIONS(X) \
  X(InitSubSystem) X(QuitSubSystem) X(SetHint) X(ResetHint) X(GetError) \
  X(CreateWindowWithProperties) X(CreateProperties) X(DestroyProperties) \
  X(SetStringProperty) X(SetNumberProperty) X(SetBooleanProperty) \
  X(DestroyWindow) X(GetWindowProperties) X(HideWindow) X(ShowWindow) X(RaiseWindow) X(RestoreWindow) \
  X(GetPointerProperty) X(GetNumberProperty) X(SetWindowSize) X(MaximizeWindow) \
  X(GetWindowSize) X(GetWindowSizeInPixels) X(SyncWindow) X(GetWindowID) X(PollEvent) \
  X(GetWindowTitle) X(SetWindowTitle) X(GetWindowPosition) X(GetWindowFlags) X(GetCurrentVideoDriver) \
  X(CreateSurfaceFrom) X(SetWindowIcon) X(DestroySurface) \
  X(GetDisplayForWindow) X(GetDisplayBounds) X(GetCurrentDisplayMode) X(GetTicksNS) X(GetSystemTheme) \
  X(StartTextInput) X(StopTextInput) X(SetTextInputArea) X(PeepEvents) \
  X(PushEvent) X(GetScancodeFromName) X(GetKeyFromScancode) X(SetWindowAspectRatio) X(GetModState) X(SetWindowFullscreen) \
  X(AddEventWatch) X(RemoveEventWatch) X(SetX11EventHook) \
  X(GetEnvironment) X(SetEnvironmentVariable) X(EnableScreenSaver) X(DisableScreenSaver) X(CreateSystemCursor) X(SetCursor) X(DestroyCursor) X(ShowCursor) X(HideCursor) \
  X(OpenGamepad) X(CloseGamepad) X(GetGamepadName) X(GetGamepadVendor) X(GetGamepadProduct) \
  X(GetGamepadProperties) X(GetBooleanProperty) X(RumbleGamepad) \
  X(GetClipboardText) X(SetClipboardText) X(HasClipboardData) X(GetClipboardData) X(SetClipboardData) X(free)
// libSDL3.so.0 from the system; else the copy Tools/Fetch/fetch-sdl3.py builds for hosts without SDL3:
// <prefix>/lib/bifrost beside an installed emulator, or Tools/sdl3/lib in the checkout above the executable.
void *open_sdl3() {
  if (void *system = dlopen("libSDL3.so.0", RTLD_NOW | RTLD_LOCAL)) return system;
  char exe[PATH_MAX];
  const ssize_t length = readlink("/proc/self/exe", exe, sizeof exe - 1);
  if (length <= 0) return nullptr;
  std::string directory(exe, static_cast<size_t>(length));
  for (int depth = 0; depth < 5; ++depth) {
    const size_t slash = directory.rfind('/');
    if (slash == std::string::npos || slash == 0) break;
    directory.resize(slash);
    for (const char *relative : {"/lib/bifrost/libSDL3.so.0", "/Tools/sdl3/lib/libSDL3.so.0"})
      if (void *local = dlopen((directory + relative).c_str(), RTLD_NOW | RTLD_LOCAL)) return local;
  }
  return nullptr;
}
struct Sdl3 {
#define DECLARE(fn) decltype(&SDL_##fn) fn = nullptr;
  SDL3_FUNCTIONS(DECLARE)
#undef DECLARE
  ~Sdl3() { if (module) dlclose(module); }
  bool load() {
    if (module) return true;
    void *candidate = open_sdl3();
    if (!candidate) return false;
#define RESOLVE(fn) fn = reinterpret_cast<decltype(fn)>(dlsym(candidate, "SDL_" #fn)); \
    if (!fn) { dlclose(candidate); return false; }
    SDL3_FUNCTIONS(RESOLVE)
#undef RESOLVE
    module = candidate;
    return true;
  }
  void *module = nullptr;
};
#undef SDL3_FUNCTIONS
// Host pixels per desktop unit of the SDL window, shared with its layers.
using PixelRatio = std::shared_ptr<std::atomic<double>>;
// How a fixed-size app (set_fixed_size) maps onto the window: app pixels are
// scaled by `scale` and offset by (x, y) window pixels. Identity otherwise.
// One window per process, read by every layer.
struct AppFit {
  std::atomic<double> scale{1.0}, x{0.0}, y{0.0};
};
AppFit g_fit;
class WaylandPixels;
// Every live layer, so a changed fit repositions them without waiting for the app to redraw.
std::vector<WaylandPixels *> g_layers;
// A scale event can refit a layer while the renderer updates or releases it. Guard the list and its
// layers' geometry, but never hold this across an SDL poll, EGL call or Wayland roundtrip.
std::mutex g_layer_geometry_mu;
// Maps a layer's pixel-sized buffers onto the parent window's desktop
// coordinates, as SDL does for the primary surface. wp_viewporter scales by
// any (fractional) ratio; without it, an integer ratio uses the core buffer
// scale (wl_surface v3), whose buffers must be multiples of the scale. Both
// are double-buffered surface state: the next commit applies them.
class SurfaceScale {
public:
  ~SurfaceScale() { reset(); }
  // Before the surface and the event queue its proxies use are destroyed.
  void reset() {
    if (viewport_) wp_viewport_destroy(viewport_);
    if (viewporter_) wp_viewporter_destroy(viewporter_);
    viewport_ = nullptr; viewporter_ = nullptr; surface_ = nullptr;
  }
  void bind(wl_registry *registry, uint32_t id, const char *name) {
    if (!viewporter_ && !std::strcmp(name, wp_viewporter_interface.name))
      viewporter_ = static_cast<wp_viewporter *>(wl_registry_bind(registry, id, &wp_viewporter_interface, 1));
  }
  void attach(wl_surface *surface, uint32_t compositor_version) {
    surface_ = surface;
    compositor_version_ = compositor_version;
    if (viewporter_) viewport_ = wp_viewporter_get_viewport(viewporter_, surface);
  }
  // w x h app pixels of frame. `scaled`: the buffer has another size (SurfaceHolder.setFixedSize) and is stretched to
  // the frame, which needs wp_viewporter; without it such a buffer shows at its own size.
  void apply(int32_t w, int32_t h, double ratio, bool scaled = false) {
    if (!surface_) return;
    if (viewport_) {
      // -1 unsets the destination: an unscaled layer keeps its buffer size.
      const bool unset = ratio == 1.0 && !scaled;
      int32_t dw = unset ? -1 : std::max<int32_t>(1, int32_t(std::lround(w / ratio)));
      int32_t dh = unset ? -1 : std::max<int32_t>(1, int32_t(std::lround(h / ratio)));
      if (dw != dest_w_ || dh != dest_h_) wp_viewport_set_destination(viewport_, dw, dh);
      dest_w_ = dw; dest_h_ = dh;
      return;
    }
    const long n = std::lround(ratio);
    // The buffer must be a multiple of the scale (a protocol error otherwise), and only a frame-sized buffer is known to be.
    const int32_t scale = !scaled && n >= 1 && std::fabs(ratio - double(n)) < 1e-6 && w % n == 0 && h % n == 0
        ? int32_t(n) : 1;
    if (scale != buffer_scale_ && compositor_version_ >= 3) {
      wl_surface_set_buffer_scale(surface_, scale);
      buffer_scale_ = scale;
    }
  }
  // wl_surface.set_buffer_transform (v2): how the buffer is turned (frost::wayland_buffer_transform). Double-buffered:
  // the next commit, the layer's or EGL's, applies it with the buffer.
  void buffer_transform(int32_t transform) {
    if (!surface_ || transform == buffer_transform_ || compositor_version_ < 2) return;
    wl_surface_set_buffer_transform(surface_, transform);
    buffer_transform_ = transform;
  }
  // A window-pixel coordinate in the parent's desktop coordinates.
  static int32_t to_desktop(int32_t pixels, double ratio) {
    return int32_t(std::lround(pixels / ratio));
  }
private:
  wp_viewporter *viewporter_ = nullptr;
  wp_viewport *viewport_ = nullptr;
  wl_surface *surface_ = nullptr;
  uint32_t compositor_version_ = 1;
  int32_t dest_w_ = -1, dest_h_ = -1, buffer_scale_ = 1, buffer_transform_ = 0;
};
// An SDL gamepad button as Android reports it for an Xbox 360 pad
// (Vendor_045e_Product_028e.kl, android-15.0.0_r1); 0 for the d-pad, which is
// the HAT axes there, and for buttons such a pad does not have (paddles, misc).
int android_gamepad_key(int button) {
  switch (button) {
  case SDL_GAMEPAD_BUTTON_SOUTH: return 96;           // KEYCODE_BUTTON_A
  case SDL_GAMEPAD_BUTTON_EAST: return 97;            // KEYCODE_BUTTON_B
  case SDL_GAMEPAD_BUTTON_WEST: return 99;            // KEYCODE_BUTTON_X
  case SDL_GAMEPAD_BUTTON_NORTH: return 100;          // KEYCODE_BUTTON_Y
  case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return 102;  // KEYCODE_BUTTON_L1
  case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return 103; // KEYCODE_BUTTON_R1
  case SDL_GAMEPAD_BUTTON_LEFT_STICK: return 106;     // KEYCODE_BUTTON_THUMBL
  case SDL_GAMEPAD_BUTTON_RIGHT_STICK: return 107;    // KEYCODE_BUTTON_THUMBR
  case SDL_GAMEPAD_BUTTON_START: return 108;          // KEYCODE_BUTTON_START
  case SDL_GAMEPAD_BUTTON_BACK: return 109;           // KEYCODE_BUTTON_SELECT
  case SDL_GAMEPAD_BUTTON_GUIDE: return 110;          // KEYCODE_BUTTON_MODE
  default: return 0;
  }
}
// SDL axis values (sticks -32768..32767, triggers 0..32767) in Android's ranges.
float android_gamepad_axis(int16_t value) {
  return std::max(-1.0f, static_cast<float>(value) / 32767.0f);
}
// A resting stick is never quite still, and each change would be a joystick motion for the app. Android's
// JoystickInputMapper passes a change on when it is larger than a quarter of the axis's flat range (4096 of 32767 here,
// FrameworkGamepads) or comes nearer to the centre within that quarter. Here that holds inside the flat range only, so a
// stick in use keeps its full resolution.
bool stick_drift(float value, float reported) {
  constexpr float kFlat = 4096.0f / 32767.0f, kFilter = kFlat * 0.25f;
  const float now = std::fabs(value), before = std::fabs(reported);
  return now < kFlat && before < kFlat && std::fabs(value - reported) <= kFilter && !(now < kFilter && now < before);
}
// Android keycodes; SDL scancodes never cross the plugin ABI.
int android_key(SDL_Scancode key) {
  if (key >= SDL_SCANCODE_A && key <= SDL_SCANCODE_Z) return 29 + key - SDL_SCANCODE_A;
  if (key >= SDL_SCANCODE_1 && key <= SDL_SCANCODE_9) return 8 + key - SDL_SCANCODE_1;
  if (key >= SDL_SCANCODE_F1 && key <= SDL_SCANCODE_F12) return 131 + key - SDL_SCANCODE_F1;
  switch (key) {
  case SDL_SCANCODE_0: return 7;
  case SDL_SCANCODE_SPACE: return 62;
  case SDL_SCANCODE_RETURN: case SDL_SCANCODE_KP_ENTER: return 66;
  case SDL_SCANCODE_BACKSPACE: return 67;
  case SDL_SCANCODE_ESCAPE: return 111;
  case SDL_SCANCODE_TAB: return 61;
  case SDL_SCANCODE_DELETE: return 112;
  case SDL_SCANCODE_LEFT: return 21;
  case SDL_SCANCODE_RIGHT: return 22;
  case SDL_SCANCODE_UP: return 19;
  case SDL_SCANCODE_DOWN: return 20;
  case SDL_SCANCODE_HOME: return 122;
  case SDL_SCANCODE_END: return 123;
  case SDL_SCANCODE_PAGEUP: return 92;
  case SDL_SCANCODE_PAGEDOWN: return 93;
  case SDL_SCANCODE_INSERT: return 124;
  case SDL_SCANCODE_LSHIFT: return 59;
  case SDL_SCANCODE_RSHIFT: return 60;
  case SDL_SCANCODE_LCTRL: return 129;
  case SDL_SCANCODE_RCTRL: return 130;
  case SDL_SCANCODE_LALT: return 57;
  case SDL_SCANCODE_RALT: return 58;
  case SDL_SCANCODE_MINUS: return 69;
  case SDL_SCANCODE_EQUALS: return 70;
  case SDL_SCANCODE_LEFTBRACKET: return 71;
  case SDL_SCANCODE_RIGHTBRACKET: return 72;
  case SDL_SCANCODE_BACKSLASH: return 73;
  case SDL_SCANCODE_SEMICOLON: return 74;
  case SDL_SCANCODE_APOSTROPHE: return 75;
  case SDL_SCANCODE_COMMA: return 55;
  case SDL_SCANCODE_PERIOD: return 56;
  case SDL_SCANCODE_SLASH: return 76;
  case SDL_SCANCODE_GRAVE: return 68;
  default: return 0;
  }
}
#endif
#if defined(BIFROST_USE_SDL3)
// Legacy popups, solid dim layers and host overlays supply straight-alpha ARGB.
inline uint32_t premultiply(uint32_t p) {
  const uint32_t a = p >> 24;
  if (a == 255) return p;
  if (a == 0) return 0;
  auto channel = [a](uint32_t c) { return (c * a + 127) / 255; };
  return (a << 24) | (channel((p >> 16) & 255) << 16) | (channel((p >> 8) & 255) << 8) |
         channel(p & 255);
}
// Rows to a premultiplied destination. A window is nearly always opaque, and
// premultiply() is the identity then, so a block of pixels is tested at once
// and copied whole; only a block with real alpha is converted. The result is
// the same either way.
inline void premultiply_scalar_tail(uint32_t *out, const uint32_t *in, size_t from, size_t n) {
  for (size_t i = from; i < n; ++i) out[i] = premultiply(in[i]);
}
#if defined(BIFROST_WINDOW_AVX2)
// Eight pixels at a time: each channel times its pixel's alpha, then the exact
// rounded division by 255 that premultiply() spells out per channel. Alpha is
// put back untouched, since (a * a + 127) / 255 is not a.
__attribute__((target("avx2"))) inline void premultiply_rows_avx2(uint32_t *out, const uint32_t *in,
                                                                 size_t n) {
  const __m256i zero = _mm256_setzero_si256();
  const __m256i round = _mm256_set1_epi16(127);
  const __m256i one = _mm256_set1_epi16(1);
  // Within each 32-bit lane the bytes are B, G, R, A; spread A over all four.
  const __m256i spread = _mm256_setr_epi8(3, 3, 3, 3, 7, 7, 7, 7, 11, 11, 11, 11, 15, 15, 15, 15,
                                          3, 3, 3, 3, 7, 7, 7, 7, 11, 11, 11, 11, 15, 15, 15, 15);
  const __m256i keep_alpha = _mm256_set1_epi32(static_cast<int>(0xFF000000u));
  const __m256i keep_rgb = _mm256_set1_epi32(0x00FFFFFF);
  size_t i = 0;
  for (; i + 8 <= n; i += 8) {
    const __m256i x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(in + i));
    if (_mm256_movemask_epi8(_mm256_cmpeq_epi32(_mm256_and_si256(x, keep_alpha), keep_alpha)) == -1) {
      _mm256_storeu_si256(reinterpret_cast<__m256i *>(out + i), x);
      continue;
    }
    const __m256i a = _mm256_shuffle_epi8(x, spread);
    __m256i lo = _mm256_mullo_epi16(_mm256_unpacklo_epi8(x, zero), _mm256_unpacklo_epi8(a, zero));
    __m256i hi = _mm256_mullo_epi16(_mm256_unpackhi_epi8(x, zero), _mm256_unpackhi_epi8(a, zero));
    lo = _mm256_add_epi16(lo, round);
    hi = _mm256_add_epi16(hi, round);
    // floor(t / 255) == (t + (t >> 8) + 1) >> 8 for the t this can produce.
    lo = _mm256_srli_epi16(_mm256_add_epi16(_mm256_add_epi16(lo, _mm256_srli_epi16(lo, 8)), one), 8);
    hi = _mm256_srli_epi16(_mm256_add_epi16(_mm256_add_epi16(hi, _mm256_srli_epi16(hi, 8)), one), 8);
    const __m256i v = _mm256_packus_epi16(lo, hi);
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(out + i),
                        _mm256_or_si256(_mm256_and_si256(v, keep_rgb),
                                        _mm256_and_si256(x, keep_alpha)));
  }
  premultiply_scalar_tail(out, in, i, n);
}
// The host it runs on decides this, not the build: an AVX2 host gets the wide
// loop, everything else keeps the scalar one.
inline bool host_has_avx2() {
  static const bool yes = __builtin_cpu_supports("avx2") != 0;
  return yes;
}
#endif
inline void premultiply_rows(uint32_t *out, const uint32_t *in, size_t n) {
#if defined(BIFROST_WINDOW_AVX2)
  if (host_has_avx2()) { premultiply_rows_avx2(out, in, n); return; }
#endif
#if defined(__SSE2__)
  const __m128i alpha = _mm_set1_epi32(static_cast<int>(0xFF000000u));
  size_t i = 0;
  for (; i + 4 <= n; i += 4) {
    const __m128i x = _mm_loadu_si128(reinterpret_cast<const __m128i *>(in + i));
    if (_mm_movemask_epi8(_mm_cmpeq_epi32(_mm_and_si128(x, alpha), alpha)) == 0xFFFF)
      _mm_storeu_si128(reinterpret_cast<__m128i *>(out + i), x);
    else
      premultiply_scalar_tail(out, in, i, i + 4);
  }
  premultiply_scalar_tail(out, in, i, n);
#else
  premultiply_scalar_tail(out, in, 0, n);
#endif
}
class PixelLayer {
public:
  virtual ~PixelLayer() = default;
  // Android RGBA is already premultiplied. An opaque layer's alpha is ignored (`opaque` is for RGBA only).
  static void copy_row(uint32_t *out, const uint32_t *in, size_t n, bool rgba, bool opaque) {
    if (rgba) rgba_row(out, in, n, opaque ? 0xFF000000u : 0u);
    else premultiply_rows(out, in, n);
  }

  // `changed` is the part of argb that differs from the last show (null: all of it).
  virtual int show(int32_t x, int32_t y, int32_t w, int32_t h, const uint32_t *argb, const PixelBox *changed,
                   int32_t rgba_stride = 0, bool opaque = false) = 0;
  virtual uintptr_t native_layer() const = 0;
  virtual void below(uintptr_t sibling) = 0;
};
// A desynchronized subsurface with shared-memory buffers. Its empty input
// region leaves pointer focus on the primary surface.
class WaylandPixels final : public PixelLayer {
public:
  WaylandPixels(wl_display *display, wl_surface *parent, PixelRatio ratio)
      : display_(display), parent_(parent), ratio_(std::move(ratio)) {
    queue_ = wl_display_create_queue(display_);
    if (!queue_) return;
    auto wrapper = static_cast<wl_display *>(wl_proxy_create_wrapper(display_));
    wl_proxy_set_queue(reinterpret_cast<wl_proxy *>(wrapper), queue_);
    registry_ = wl_display_get_registry(wrapper);
    wl_proxy_wrapper_destroy(wrapper);
    static const wl_registry_listener listener = {
      [](void *data, wl_registry *registry, uint32_t id, const char *name, uint32_t version) {
        auto &self = *static_cast<WaylandPixels *>(data);
        if (!std::strcmp(name, "wl_compositor")) {
          self.compositor_version_ = version < 4 ? version : 4;  // 4: damage_buffer
          self.compositor_ = static_cast<wl_compositor *>(
              wl_registry_bind(registry, id, &wl_compositor_interface, self.compositor_version_));
        } else if (!std::strcmp(name, "wl_subcompositor"))
          self.subcompositor_ = static_cast<wl_subcompositor *>(
              wl_registry_bind(registry, id, &wl_subcompositor_interface, 1));
        else if (!std::strcmp(name, "wl_shm"))
          self.shm_ = static_cast<wl_shm *>(wl_registry_bind(registry, id, &wl_shm_interface, 1));
        else self.scale_.bind(registry, id, name);
      }, [](void *, wl_registry *, uint32_t) {}};
    wl_registry_add_listener(registry_, &listener, this);
    if (wl_display_roundtrip_queue(display_, queue_) < 0 || !compositor_ || !subcompositor_ || !shm_)
      return;
    surface_ = wl_compositor_create_surface(compositor_);
    subsurface_ = wl_subcompositor_get_subsurface(subcompositor_, surface_, parent_);
    wl_subsurface_set_desync(subsurface_);
    scale_.attach(surface_, compositor_version_);
    {
      std::lock_guard lock(g_layer_geometry_mu);
      g_layers.push_back(this);
    }
    wl_region *none = wl_compositor_create_region(compositor_);
    wl_surface_set_input_region(surface_, none);
    wl_region_destroy(none);
  }
  ~WaylandPixels() override {
    {
      std::lock_guard lock(g_layer_geometry_mu);
      g_layers.erase(std::remove(g_layers.begin(), g_layers.end(), this), g_layers.end());
    }
    for (auto &buffer : buffers_) release(buffer);
    scale_.reset();
    if (subsurface_) wl_subsurface_destroy(subsurface_);
    if (surface_) wl_surface_destroy(surface_);
    if (parent_ && surface_) wl_surface_commit(parent_);
    if (shm_) wl_shm_destroy(shm_);
    if (subcompositor_) wl_subcompositor_destroy(subcompositor_);
    if (compositor_) wl_compositor_destroy(compositor_);
    if (registry_) wl_registry_destroy(registry_);
    if (display_) wl_display_flush(display_);
    if (queue_) wl_event_queue_destroy(queue_);
  }
  bool ready() const { return surface_ != nullptr; }
  wl_surface* surface() const { return surface_; }
  void buffer_transform(int32_t transform) {
    std::lock_guard lock(g_layer_geometry_mu);
    scale_.buffer_transform(transform);
  }
  uintptr_t native_layer() const override { return reinterpret_cast<uintptr_t>(surface_); }
  void below(uintptr_t sibling) override {
    if (sibling) { wl_subsurface_place_below(subsurface_, reinterpret_cast<wl_surface*>(sibling)); wl_surface_commit(parent_); }
  }
  // The last geometry again, after the window's fit changed.
  void refit_locked(const PixelRatio &owner) {
    if (ratio_ == owner && surface_ && last_w_ > 0) {
      geometry_locked(last_x_, last_y_, last_w_, last_h_, last_scaled_);
      wl_surface_commit(surface_); wl_display_flush(display_);
    }
  }
  // A frame of w x h app pixels at (x, y); `scaled` when the buffer behind it has another size (EGL layers only).
  void geometry(int32_t x, int32_t y, int32_t w, int32_t h, bool scaled = false) {
    std::lock_guard lock(g_layer_geometry_mu);
    geometry_locked(x, y, w, h, scaled);
  }
  // Only show() commits a surface it drew, and a paused video sends it no next frame: apply a new size to the pixels
  // held, stretched until one comes. Not to another cut of the frame (a layer scrolled partly off), which stretching
  // would distort, nor to a native window's surface, which is EGL's to commit.
  void apply_to_held(int32_t w, int32_t h) {
    std::lock_guard lock(g_layer_geometry_mu);
    if (!holds_shape(w, h)) return;
    wl_surface_commit(surface_); wl_display_flush(display_);
  }
  void hide() {
    std::lock_guard lock(g_layer_geometry_mu);
    if (!surface_) return;
    held_w_ = held_h_ = 0;
    wl_surface_attach(surface_, nullptr, 0, 0);
    wl_surface_commit(surface_); wl_display_flush(display_);
  }

  // For a swapchain, whose driver attaches the buffers from now on.
  AndroidVulkanTarget vulkan_target() {
    std::lock_guard lock(g_layer_geometry_mu);
    held_w_ = held_h_ = 0;
    return {AndroidVulkanTarget::System::Wayland, display_, reinterpret_cast<uint64_t>(surface_), &g_layer_geometry_mu};
  }

  // Only what the target buffer lacks is copied: the change, and what changed while the other buffer was shown.
  int show(int32_t x, int32_t y, int32_t w, int32_t h, const uint32_t *argb, const PixelBox *changed,
           int32_t rgba_stride = 0, bool opaque = false) override {
    wl_display_dispatch_queue_pending(display_, queue_);  // buffer releases
    Buffer *target = nullptr;
    for (auto &buffer : buffers_)
      if (!buffer.busy && buffer.w == w && buffer.h == h) { target = &buffer; break; }
    if (!target)
      for (auto &buffer : buffers_)
        if (!buffer.busy) { release(buffer); if (!allocate(buffer, w, h)) return -ENOMEM; target = &buffer; break; }
    if (!target) return -EAGAIN;  // both buffers are still on screen; redraw next frame
    bool same_size;
    { std::lock_guard lock(g_layer_geometry_mu); same_size = w == held_w_ && h == held_h_; }
    // All of a frame of another size is new to the desktop, as in X11Pixels.
    const PixelBox change = changed && same_size ? changed->clipped(w, h) : PixelBox::of(0, 0, w, h);
    PixelBox copy = target->stale;
    copy.unite(change);
    auto *out = static_cast<uint32_t *>(target->data);
    for (int32_t row = copy.y0; row < copy.y1; ++row)
      copy_row(out + size_t(row) * w + copy.x0, argb + size_t(row) * (rgba_stride ? rgba_stride : w) + copy.x0,
               size_t(copy.width()), rgba_stride != 0, opaque);
    target->stale = {};
    for (auto &buffer : buffers_)
      if (&buffer != target) buffer.stale.missed(change, w, h, buffer.w, buffer.h);
    target->busy = true;
    std::lock_guard lock(g_layer_geometry_mu);
    held_w_ = w; held_h_ = h;
    geometry_locked(x, y, w, h);
    wl_surface_attach(surface_, target->buffer, 0, 0);
    // Damage says what differs from the buffer shown before, which held everything but `change`.
    if (compositor_version_ >= 4) {
      if (!change.empty()) wl_surface_damage_buffer(surface_, change.x0, change.y0, change.width(), change.height());
    } else {
      wl_surface_damage(surface_, 0, 0, w, h);
    }
    wl_surface_commit(surface_);
    wl_display_flush(display_);
    return 0;
  }
private:
  // The caller holds g_layer_geometry_mu while referring to the last frame or submitting its geometry.
  void geometry_locked(int32_t x, int32_t y, int32_t w, int32_t h, bool scaled = false) {
    last_x_ = x; last_y_ = y; last_w_ = w; last_h_ = h; last_scaled_ = scaled;
    // Desktop units per app pixel: the window's pixel ratio divided by the fit scale.
    const double fit = g_fit.scale.load();
    const double ratio = ratio_->load() / fit;
    // Held pixels of another size are stretched to the frame, which needs a destination at a ratio of 1 too.
    const bool stretched = holds_shape(w, h) && (w != held_w_ || h != held_h_);
    scale_.apply(w, h, ratio, scaled || stretched);
    const double window_ratio = ratio_->load();
    const int32_t dx = int32_t(std::lround((x * fit + g_fit.x.load()) / window_ratio));
    const int32_t dy = int32_t(std::lround((y * fit + g_fit.y.load()) / window_ratio));
    if (dx != x_ || dy != y_) {
      wl_subsurface_set_position(subsurface_, dx, dy);
      wl_surface_commit(parent_);
      x_ = dx; y_ = dy;
    }
  }
  // Whether the pixels held have a w x h frame's shape, to within 1% (a resized layer rounds each side).
  bool holds_shape(int32_t w, int32_t h) const {
    const int64_t a = int64_t(w) * held_h_, b = int64_t(h) * held_w_;
    return held_w_ > 0 && std::llabs(a - b) * 100 <= a;
  }
  // stale: the part of the pixels that changed since this buffer last held them (all of a new buffer).
  struct Buffer { wl_buffer *buffer = nullptr; void *data = nullptr; size_t size = 0; int32_t w = 0, h = 0; bool busy = false;
                  PixelBox stale; };
  bool allocate(Buffer &buffer, int32_t w, int32_t h) {
    const size_t size = size_t(w) * h * 4;
    int fd = memfd_create("bifrost-popup", MFD_CLOEXEC);
    if (fd < 0) return false;
    void *data = ftruncate(fd, off_t(size)) ? MAP_FAILED
        : mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) { ::close(fd); return false; }
    wl_shm_pool *pool = wl_shm_create_pool(shm_, fd, int32_t(size));
    buffer.buffer = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    ::close(fd);
    static const wl_buffer_listener listener = {
      [](void *data, wl_buffer *) { static_cast<Buffer *>(data)->busy = false; }};
    wl_buffer_add_listener(buffer.buffer, &listener, &buffer);
    buffer.data = data; buffer.size = size; buffer.w = w; buffer.h = h; buffer.busy = false;
    buffer.stale = PixelBox::of(0, 0, w, h);
    return true;
  }
  static void release(Buffer &buffer) {
    if (buffer.buffer) wl_buffer_destroy(buffer.buffer);
    if (buffer.data) munmap(buffer.data, buffer.size);
    buffer = Buffer{};
  }
  wl_display *display_;
  wl_surface *parent_;
  wl_event_queue *queue_ = nullptr;
  wl_registry *registry_ = nullptr;
  wl_compositor *compositor_ = nullptr;
  wl_subcompositor *subcompositor_ = nullptr;
  wl_shm *shm_ = nullptr;
  wl_surface *surface_ = nullptr;
  wl_subsurface *subsurface_ = nullptr;
  PixelRatio ratio_;
  uint32_t compositor_version_ = 1;
  SurfaceScale scale_;
  Buffer buffers_[2];
  int32_t x_ = INT32_MIN, y_ = INT32_MIN; // desktop coordinates
  int32_t held_w_ = 0, held_h_ = 0;  // the pixels show() last put up; 0 for none, as on a native window's surface
  int32_t last_x_ = 0, last_y_ = 0, last_w_ = 0, last_h_ = 0; // app pixels
  bool last_scaled_ = false;
};
// Opaque content for a toplevel that nothing else draws into: black, or the start picture until the app has drawn. A Wayland
// toplevel, and every subsurface below it, stays unmapped until a buffer is
// committed to its own surface. SurfaceView layers are subsurfaces, so the
// SDL window needs a backdrop whenever no EGL surface renders into it.
class WaylandBackdrop {
public:
  ~WaylandBackdrop() { reset(); }
  // Sized in buffer pixels; SDL's viewport or buffer scale maps it to the window.
  bool show(wl_display *display, wl_surface *surface, int32_t w, int32_t h, const StartPicture *picture) {
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384) return false;
    if (surface_ && (surface_ != surface || display_ != display)) reset();
    if (surface_ == surface && w_ == w && h_ == h && picture_ == picture) return true;
    if (!shm_ && !bind(display)) { reset(); return false; }
    const size_t size = size_t(w) * h * 4;
    int fd = memfd_create("bifrost-backdrop", MFD_CLOEXEC);
    if (fd < 0) return false;
    if (ftruncate(fd, off_t(size))) { ::close(fd); return false; }
    if (void *pixels = picture ? mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED; pixels != MAP_FAILED) {
      picture->paint(static_cast<uint32_t *>(pixels), w, h);
      munmap(pixels, size);
    }
    wl_shm_pool *pool = wl_shm_create_pool(shm_, fd, int32_t(size));  // zero-filled without a picture: black
    wl_buffer *buffer = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    ::close(fd);
    if (!buffer) return false;
    // Replace the previous buffer only once the new one is committed.
    wl_surface_attach(surface, buffer, 0, 0);
    wl_surface_damage(surface, 0, 0, INT32_MAX, INT32_MAX);
    wl_surface_commit(surface);
    if (buffer_) wl_buffer_destroy(buffer_);
    buffer_ = buffer; surface_ = surface; w_ = w; h_ = h; picture_ = picture;
    wl_display_flush(display_);
    return true;
  }
  bool active() const { return buffer_ != nullptr; }
  // The surface was unmapped, which took its buffer away: the next show() attaches one whatever its size.
  void unmapped() { w_ = h_ = 0; }
  // The same picture again: what the surface's acknowledged state waits for (commit_window_state).
  void commit() {
    if (!surface_) return;
    wl_surface_commit(surface_);
    wl_display_flush(display_);
  }
  // The SDL window, and so its wl_surface, outlives this backdrop.
  void reset() {
    if (buffer_) wl_buffer_destroy(buffer_);
    if (shm_) wl_shm_destroy(shm_);
    if (registry_) wl_registry_destroy(registry_);
    if (display_) wl_display_flush(display_);
    if (queue_) wl_event_queue_destroy(queue_);
    buffer_ = nullptr; shm_ = nullptr; registry_ = nullptr; queue_ = nullptr;
    display_ = nullptr; surface_ = nullptr; w_ = h_ = 0; picture_ = nullptr;
  }
private:
  bool bind(wl_display *display) {
    display_ = display;
    queue_ = wl_display_create_queue(display);
    if (!queue_) return false;
    auto wrapper = static_cast<wl_display *>(wl_proxy_create_wrapper(display));
    wl_proxy_set_queue(reinterpret_cast<wl_proxy *>(wrapper), queue_);
    registry_ = wl_display_get_registry(wrapper);
    wl_proxy_wrapper_destroy(wrapper);
    static const wl_registry_listener listener = {
      [](void *data, wl_registry *registry, uint32_t id, const char *name, uint32_t) {
        auto &self = *static_cast<WaylandBackdrop *>(data);
        if (!std::strcmp(name, "wl_shm"))
          self.shm_ = static_cast<wl_shm *>(wl_registry_bind(registry, id, &wl_shm_interface, 1));
      }, [](void *, wl_registry *, uint32_t) {}};
    wl_registry_add_listener(registry_, &listener, this);
    return wl_display_roundtrip_queue(display, queue_) >= 0 && shm_;
  }
  wl_display *display_ = nullptr;
  wl_event_queue *queue_ = nullptr;
  wl_registry *registry_ = nullptr;
  wl_shm *shm_ = nullptr;
  wl_buffer *buffer_ = nullptr;
  wl_surface *surface_ = nullptr;
  int32_t w_ = 0, h_ = 0;
  const StartPicture *picture_ = nullptr;  // what the buffer shows; only compared
};
// A layer X11Layers draws from pixels.
class X11Pixels final : public PixelLayer {
public:
  explicit X11Pixels(std::shared_ptr<X11Layers> layers) : layers_(std::move(layers)), layer_(layers_->add()) {}
  ~X11Pixels() override { layers_->remove(layer_); }
  bool ready() const { return layer_ != 0; }
  uintptr_t native_layer() const override { return layer_; }
  void below(uintptr_t sibling) override { if (sibling) layers_->below(layer_, sibling); }
  int show(int32_t x, int32_t y, int32_t w, int32_t h, const uint32_t *argb, const PixelBox *changed,
           int32_t rgba_stride = 0, bool opaque = false) override {
    if (w <= 0 || h <= 0) return -EINVAL;
    const bool whole = !changed || w != w_ || h != h_;
    const PixelBox box = whole ? PixelBox::of(0, 0, w, h) : changed->clipped(w, h);
    layers_->place(layer_, x, y, w, h, w, h);
    w_ = w; h_ = h;
    return put_rows(*layers_, layer_, box, w, argb, rgba_stride, opaque, pixels_);
  }
  // The box of a frame `w` pixels wide, converted into `scratch` for the layer.
  static int put_rows(X11Layers &layers, X11Layers::Id layer, const PixelBox &box, int32_t w, const uint32_t *argb,
                      int32_t rgba_stride, bool opaque, std::vector<uint32_t> &scratch) {
    const size_t width = size_t(box.width()), stride = size_t(rgba_stride ? rgba_stride : w);
    scratch.resize(width * size_t(box.height()));
    for (int32_t row = 0; row < box.height(); ++row)
      copy_row(scratch.data() + size_t(row) * width, argb + size_t(box.y0 + row) * stride + box.x0, width,
               rgba_stride != 0, opaque);
    return layers.put(layer, box, scratch.data());
  }
private:
  std::shared_ptr<X11Layers> layers_;
  X11Layers::Id layer_;
  int32_t w_ = 0, h_ = 0;
  std::vector<uint32_t> pixels_;
};
class WaylandSurfaceBackend final : public AndroidWindowBackend {
public:
  WaylandSurfaceBackend(wl_display* display, wl_surface* parent, int32_t width, int32_t height,
                        PixelRatio ratio, uintptr_t below = 0) : display_(display), pixels_(std::make_unique<WaylandPixels>(display, parent, std::move(ratio))) {
    if (pixels_->ready() && egl_.create) {
      pixels_->geometry(0, 0, width, height);
      window_ = egl_.create(pixels_->surface(), width, height);
      pixels_->below(below);
    }
  }
  ~WaylandSurfaceBackend() override { close(); }
  const char* name() const noexcept override { return "wayland-surface"; }
  uintptr_t layer() const override { return pixels_ ? pixels_->native_layer() : 0; }
  int place_below(uintptr_t sibling) override {
    if (!pixels_ || !sibling) return -EINVAL;
    pixels_->below(sibling);
    return 0;
  }
  int open(const char*, int32_t, int32_t) override { return window_ ? 0 : -ENODEV; }
  void close() noexcept override {
    if (window_) egl_.destroy(window_);
    window_ = nullptr;
    pixels_.reset();
  }
  int resize(int32_t width, int32_t height, bool) override {
    if (!window_ || width <= 0 || height <= 0) return -EINVAL;
    pixels_->geometry(0, 0, width, height);
    pixels_->apply_to_held(width, height);
    egl_.resize(window_, width, height, 0, 0);
    return 0;
  }
  AndroidWindowBinding binding() override { return {reinterpret_cast<uint64_t>(window_), display_}; }
  AndroidVulkanTarget vulkan_target() override { return window_ ? pixels_->vulkan_target() : AndroidVulkanTarget{}; }
  bool swap_waits_for_desktop() override { return true; }
  int poll(AndroidWindowEvent& event) override { event = {}; return 0; }
  void set_visible(bool shown) override { if (pixels_ && !shown) pixels_->hide(); }
  int present_pixels(int32_t x, int32_t y, int32_t w, int32_t h, const uint32_t* pixels) override {
    return pixels_ ? pixels_->show(x, y, w, h, pixels, nullptr) : -ENODEV;
  }
  int present_rgba(int32_t x, int32_t y, int32_t w, int32_t h, const uint32_t *rgba, int32_t stride, bool opaque) override {
    return pixels_ ? pixels_->show(x, y, w, h, rgba, nullptr, stride, opaque) : -ENODEV;
  }
  int surface_geometry(const AndroidLayerGeometry &layer) override {
    if (!window_) return -ENODEV;
    // A turned buffer shows with its axes swapped: it is unscaled only when that shape is the frame's.
    const bool swap = buffer_transform_swaps_axes(layer.transform);
    const int32_t shown_w = swap ? layer.buffer_h : layer.buffer_w, shown_h = swap ? layer.buffer_w : layer.buffer_h;
    pixels_->buffer_transform(wayland_buffer_transform(layer.transform));
    pixels_->geometry(layer.x, layer.y, layer.w, layer.h, shown_w != layer.w || shown_h != layer.h);
    pixels_->apply_to_held(layer.w, layer.h);
    egl_.resize(window_, layer.buffer_w, layer.buffer_h, 0, 0);
    return 0;
  }
private:
  wl_display* display_;
  std::unique_ptr<WaylandPixels> pixels_;
  WlEglFns egl_;
  void* window_ = nullptr;
};
class X11SurfaceBackend final : public AndroidWindowBackend {
public:
  X11SurfaceBackend(std::shared_ptr<X11Layers> layers, int32_t width, int32_t height, void *display, uintptr_t below)
      : layers_(std::move(layers)), layer_(layers_->add()), display_(display) {
    layers_->place(layer_, 0, 0, width, height, width, height);
    if (below) layers_->below(layer_, below);
  }
  ~X11SurfaceBackend() override { close(); }
  const char* name() const noexcept override { return "x11-surface"; }
  uintptr_t layer() const override { return layer_; }
  int place_below(uintptr_t sibling) override {
    if (!layer_ || !sibling) return -EINVAL;
    layers_->below(layer_, sibling);
    return 0;
  }
  int open(const char*, int32_t, int32_t) override { return layer_ ? 0 : -ENODEV; }
  void close() noexcept override {
    if (layer_) layers_->remove(layer_);
    layer_ = 0;
  }
  int resize(int32_t width, int32_t height, bool) override {
    if (!layer_ || width <= 0 || height <= 0) return -EINVAL;
    layers_->place(layer_, 0, 0, width, height, width, height);
    return 0;
  }
  void set_opaque(bool opaque) override { opaque_ = opaque; }
  AndroidWindowBinding binding() override { return {layer_ ? layers_->window(layer_, opaque_) : 0, display_}; }
  AndroidVulkanTarget vulkan_target() override {
    const uint64_t window = binding().window;
    return window && display_ ? AndroidVulkanTarget{AndroidVulkanTarget::System::Xlib, display_, window} : AndroidVulkanTarget{};
  }
  int poll(AndroidWindowEvent& event) override { event = {}; return 0; }
  void set_visible(bool shown) override { if (layer_) layers_->visible(layer_, shown); }
  int present_pixels(int32_t x, int32_t y, int32_t w, int32_t h, const uint32_t* pixels) override {
    return put(x, y, w, h, pixels, 0, false);
  }
  int present_rgba(int32_t x, int32_t y, int32_t w, int32_t h, const uint32_t *rgba, int32_t stride, bool opaque) override {
    return put(x, y, w, h, rgba, stride, opaque);
  }
  // A buffer's transform (layer.transform) is not applied here: such a buffer shows unturned.
  int surface_geometry(const AndroidLayerGeometry &layer) override {
    if (!layer_) return -ENODEV;
    layers_->place(layer_, layer.x, layer.y, layer.w, layer.h, layer.buffer_w, layer.buffer_h);
    return 0;
  }
private:
  int put(int32_t x, int32_t y, int32_t w, int32_t h, const uint32_t *pixels, int32_t rgba_stride, bool opaque) {
    if (!layer_) return -ENODEV;
    if (w <= 0 || h <= 0) return -EINVAL;
    layers_->place(layer_, x, y, w, h, w, h);
    return X11Pixels::put_rows(*layers_, layer_, PixelBox::of(0, 0, w, h), w, pixels, rgba_stride, opaque, pixels_);
  }
  std::shared_ptr<X11Layers> layers_;
  X11Layers::Id layer_;
  void *display_;
  bool opaque_ = false;
  std::vector<uint32_t> pixels_;
};
// The layers of SDL's offscreen driver, which has no window to put them in: an app runs as in a window, and nothing is shown.
// EGL draws into a window that is never shown, where this computer has a display server to make one.
uintptr_t next_unseen_layer() {
  static std::atomic<uintptr_t> last{0};
  return ++last;
}
class UnseenPixels final : public PixelLayer {
public:
  int show(int32_t, int32_t, int32_t w, int32_t h, const uint32_t *argb, const PixelBox *, int32_t, bool) override {
    return w > 0 && h > 0 && argb ? 0 : -EINVAL;
  }
  uintptr_t native_layer() const override { return layer_; }
  void below(uintptr_t) override {}
private:
  const uintptr_t layer_ = next_unseen_layer();
};
class UnseenSurfaceBackend final : public AndroidWindowBackend {
public:
  UnseenSurfaceBackend(int32_t width, int32_t height) : width_(width), height_(height) {}
  const char *name() const noexcept override { return "unseen-surface"; }
  uintptr_t layer() const override { return layer_; }
  int place_below(uintptr_t sibling) override { return sibling ? 0 : -EINVAL; }
  int open(const char *, int32_t, int32_t) override { return 0; }
  void close() noexcept override { window_.reset(); }
  int resize(int32_t width, int32_t height, bool) override {
    if (width <= 0 || height <= 0) return -EINVAL;
    width_ = width; height_ = height;
    return window_ ? window_->resize(width, height, false) : 0;
  }
  AndroidWindowBinding binding() override {
    if (!window_) window_ = make_offscreen_window(offscreen_display(), width_, height_);
    return window_ ? window_->binding() : AndroidWindowBinding{};
  }
  AndroidVulkanTarget vulkan_target() override { return {.system = AndroidVulkanTarget::System::Headless}; }
  bool swap_waits_for_desktop() override { return true; }
  int poll(AndroidWindowEvent &event) override { event = {}; return 0; }
  int present_pixels(int32_t, int32_t, int32_t w, int32_t h, const uint32_t *) override { return w > 0 && h > 0 ? 0 : -EINVAL; }
  int present_rgba(int32_t, int32_t, int32_t w, int32_t h, const uint32_t *, int32_t, bool) override { return w > 0 && h > 0 ? 0 : -EINVAL; }
  int surface_geometry(const AndroidLayerGeometry &layer) override {
    return layer.buffer_w > 0 && layer.buffer_h > 0 ? resize(layer.buffer_w, layer.buffer_h, false) : 0;
  }
private:
  const uintptr_t layer_ = next_unseen_layer();
  int32_t width_, height_;
  std::unique_ptr<AndroidWindowBackend> window_;
};
#endif
#if defined(BIFROST_USE_SDL3)
// The SDL system cursor nearest each BIFROST_WINDOW_CURSOR_* shape (HIDDEN has none).
SDL_SystemCursor system_cursor(int cursor) {
  switch (cursor) {
  case BIFROST_WINDOW_CURSOR_TEXT: return SDL_SYSTEM_CURSOR_TEXT;
  case BIFROST_WINDOW_CURSOR_POINTER: return SDL_SYSTEM_CURSOR_POINTER;
  case BIFROST_WINDOW_CURSOR_WAIT: return SDL_SYSTEM_CURSOR_WAIT;
  case BIFROST_WINDOW_CURSOR_CROSSHAIR: return SDL_SYSTEM_CURSOR_CROSSHAIR;
  case BIFROST_WINDOW_CURSOR_MOVE: return SDL_SYSTEM_CURSOR_MOVE;
  case BIFROST_WINDOW_CURSOR_NOT_ALLOWED: return SDL_SYSTEM_CURSOR_NOT_ALLOWED;
  case BIFROST_WINDOW_CURSOR_EW_RESIZE: return SDL_SYSTEM_CURSOR_EW_RESIZE;
  case BIFROST_WINDOW_CURSOR_NS_RESIZE: return SDL_SYSTEM_CURSOR_NS_RESIZE;
  case BIFROST_WINDOW_CURSOR_NESW_RESIZE: return SDL_SYSTEM_CURSOR_NESW_RESIZE;
  case BIFROST_WINDOW_CURSOR_NWSE_RESIZE: return SDL_SYSTEM_CURSOR_NWSE_RESIZE;
  default: return SDL_SYSTEM_CURSOR_DEFAULT;
  }
}
#endif
#if defined(BIFROST_USE_SDL3)
// Bring a shown Wayland window to the front with the token of the click that asked for it. SDL uses a token only when it shows
// a hidden window, and its RaiseWindow asks for a new one, which a compositor refuses a window without the focus.
bool activate_wayland(wl_display *display, wl_surface *surface, const std::string &token) {
  wl_event_queue *queue = wl_display_create_queue(display);
  auto *wrapper = static_cast<wl_display *>(wl_proxy_create_wrapper(display));
  wl_proxy_set_queue(reinterpret_cast<wl_proxy *>(wrapper), queue);
  wl_registry *registry = wl_display_get_registry(wrapper);
  wl_proxy_wrapper_destroy(wrapper);
  xdg_activation_v1 *activation = nullptr;
  static const wl_registry_listener listener = {
    [](void *data, wl_registry *from, uint32_t id, const char *name, uint32_t) {
      if (!std::strcmp(name, xdg_activation_v1_interface.name))
        *static_cast<xdg_activation_v1 **>(data) =
            static_cast<xdg_activation_v1 *>(wl_registry_bind(from, id, &xdg_activation_v1_interface, 1));
    }, [](void *, wl_registry *, uint32_t) {}};
  wl_registry_add_listener(registry, &listener, &activation);
  wl_display_roundtrip_queue(display, queue);
  if (activation) {
    xdg_activation_v1_activate(activation, token.c_str(), surface);
    xdg_activation_v1_destroy(activation);
  }
  wl_registry_destroy(registry);
  wl_display_flush(display);
  wl_event_queue_destroy(queue);
  return activation != nullptr;
}
#endif
class SdlAndroidWindowBackend final : public AndroidWindowBackend {
public:
  int set_task_visible(bool visible, const std::string &activation) override {
#if defined(BIFROST_USE_SDL3)
    if (!window_) return -ENODEV;
    if (!visible) return sdl_.HideWindow(window_) ? 0 : -EIO;
    const auto flags = sdl_.GetWindowFlags(window_);
    const auto props = sdl_.GetWindowProperties(window_);
    auto display = static_cast<wl_display *>(sdl_.GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr));
    auto surface = static_cast<wl_surface *>(sdl_.GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr));
    const bool wayland = display && surface;
    bool hidden = flags & SDL_WINDOW_HIDDEN;
    // xdg-shell has no request that ends a minimise, and without a click's token the compositor refuses to activate the window. One
    // that is mapped anew is not minimised. SDL reports a suspended window (minimised, or fully covered) as occluded.
    if (wayland && !hidden && activation.empty() && (flags & SDL_WINDOW_OCCLUDED)) {
      if (!sdl_.HideWindow(window_)) return -EIO;
      hidden = true;
    }
    // SDL takes the token from here when it shows the window, and removes it.
    if (wayland && hidden && !activation.empty())
      sdl_.SetEnvironmentVariable(sdl_.GetEnvironment(), "XDG_ACTIVATION_TOKEN", activation.c_str(), true);
    if (!sdl_.ShowWindow(window_)) return -EIO;
    if (wayland && hidden && backdrop_.active()) {
      backdrop_.unmapped();
      refresh_backdrop();
    }
    if (flags & SDL_WINDOW_MINIMIZED) sdl_.RestoreWindow(window_);  // it would make a maximized window smaller
    if (wayland && !activation.empty() && (hidden || activate_wayland(display, surface, activation))) return 0;
    sdl_.RaiseWindow(window_);
    return 0;
#else
    (void)visible; (void)activation;
    return -ENOTSUP;
#endif
  }
  int set_cursor(int cursor) override {
#if defined(BIFROST_USE_SDL3)
    if (cursor < 0 || cursor >= BIFROST_WINDOW_CURSOR_COUNT) return -EINVAL;
    if (!window_) return -ENODEV;
    if (cursor == BIFROST_WINDOW_CURSOR_HIDDEN) {
      if (!sdl_.HideCursor()) return fail("HideCursor");
      cursor_hidden_ = true;
      return 0;
    }
    SDL_Cursor *&shape = cursors_[cursor];
    if (!shape) {
      shape = sdl_.CreateSystemCursor(system_cursor(cursor));
      if (!shape) return fail("CreateSystemCursor");
    }
    if (!sdl_.SetCursor(shape)) return fail("SetCursor");
    if (cursor_hidden_ && !pad_hid_cursor_ && !sdl_.ShowCursor()) return fail("ShowCursor");
    cursor_hidden_ = false;
    return 0;
#else
    (void)cursor;
    return -ENOTSUP;
#endif
  }
  int set_awake(int reason) override {
#if defined(BIFROST_USE_SDL3)
    if (reason < 0 || reason >= BIFROST_WINDOW_AWAKE_COUNT) return -EINVAL;
    if (!window_) return -ENODEV;
    // SDL keeps the request it made, with its reason: another reason needs a new one.
    if (!sdl_.EnableScreenSaver()) return fail("EnableScreenSaver");
    if (reason == BIFROST_WINDOW_AWAKE_NO) return 0;
    // The request carries the application's name: this program's file name unless told otherwise. A desktop looks that name
    // up as a menu entry to show the app's own name and icon, so meanwhile it is the app's entry (SDL_APP_ID). Afterwards it
    // is not: the sound mixer shows the name as it is.
    const char *entry = std::getenv("SDL_APP_ID");
    if (entry && *entry) sdl_.SetHint(SDL_HINT_APP_NAME, entry);  // SDL_APP_NAME, if set, wins
    sdl_.SetHint(SDL_HINT_SCREENSAVER_INHIBIT_ACTIVITY_NAME,
                 reason == BIFROST_WINDOW_AWAKE_GAME ? "Playing a game" : "Keeping the screen on");
    const bool kept = sdl_.DisableScreenSaver();
    sdl_.ResetHint(SDL_HINT_APP_NAME);
    return kept ? 0 : fail("DisableScreenSaver");
#else
    (void)reason;
    return -ENOTSUP;
#endif
  }
  int poll_clipboard(std::string &text) override {
#if defined(BIFROST_USE_SDL3)
    if (!window_ || !clipboard_stale_ || !(sdl_.GetWindowFlags(window_) & SDL_WINDOW_INPUT_FOCUS)) return 0;
    clipboard_stale_ = false;
    // Reads from the client that owns it; SDL bounds how long it waits for the data.
    char *raw = sdl_.GetClipboardText();
    if (!raw) return fail("GetClipboardText");
    const size_t length = std::strlen(raw);
    const bool carried = length > 0 && length <= BIFROST_WINDOW_CLIPBOARD_MAX;
    if (carried) text.assign(raw, length);
    sdl_.free(raw);
    clipboard_image_ = length == 0 && !clipboard_own_ && sdl_.HasClipboardData(kClipboardImage);
    return carried ? 1 : 0;
#else
    (void)text;
    return -ENOTSUP;
#endif
  }
  int set_clipboard(const std::string &text) override {
#if defined(BIFROST_USE_SDL3)
    if (!window_) return -ENODEV;
    if (!(sdl_.GetWindowFlags(window_) & SDL_WINDOW_INPUT_FOCUS)) return -EACCES;
    return sdl_.SetClipboardText(text.c_str()) ? 0 : fail("SetClipboardText");
#else
    (void)text;
    return -ENOTSUP;
#endif
  }
#if defined(BIFROST_USE_SDL3)
  bool clipboard_image_offered() override { return std::exchange(clipboard_image_, false); }
  int read_clipboard_image(std::string &png) override {
    if (!window_) return -ENODEV;
    if (!(sdl_.GetWindowFlags(window_) & SDL_WINDOW_INPUT_FOCUS)) return -EACCES;
    if (!sdl_.HasClipboardData(kClipboardImage)) return -ENOENT;
    size_t length = 0;
    void *raw = sdl_.GetClipboardData(kClipboardImage, &length);
    if (!raw) return fail("GetClipboardData");
    png.assign(static_cast<const char *>(raw), length);
    sdl_.free(raw);
    return 0;
  }
  int set_clipboard_image(std::string png) override {
    if (!window_) return -ENODEV;
    if (!(sdl_.GetWindowFlags(window_) & SDL_WINDOW_INPUT_FOCUS)) return -EACCES;
    // SDL asks for the bytes whenever a program pastes and releases them when the clipboard changes, also after a failure.
    const char *type = kClipboardImage;
    if (!sdl_.SetClipboardData(
            [](void *held, const char *wanted, size_t *size) -> const void * {
              const auto *picture = static_cast<const std::string *>(held);
              const bool ours = wanted && !std::strcmp(wanted, kClipboardImage);
              *size = ours ? picture->size() : 0;
              return ours ? picture->data() : nullptr;
            },
            [](void *held) { delete static_cast<std::string *>(held); },
            new std::string(std::move(png)), &type, 1))
      return fail("SetClipboardData");
    clipboard_own_ = true;
    return 0;
  }
#endif
  bool window_info(arm64emu::window_stats::WindowInfo &info) override {
#if defined(BIFROST_USE_SDL3)
    if (!window_) return false;
    info.title = sdl_.GetWindowTitle(window_);
    sdl_.GetWindowPosition(window_, &info.x, &info.y);
    sdl_.GetWindowSizeInPixels(window_, &info.w, &info.h);
    auto flags = sdl_.GetWindowFlags(window_);
    info.visible = (flags & SDL_WINDOW_INPUT_FOCUS) &&
                   !(flags & (SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED));
    auto props = sdl_.GetWindowProperties(window_);
    info.xwindow = sdl_.GetNumberProperty(props, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0);
    info.hidden = flags & (SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED | SDL_WINDOW_OCCLUDED);
    return true;
#else
    (void)info;
    return false;
#endif
  }
#if defined(BIFROST_USE_SDL3)
  BenchmarkKey take_benchmark_key() override { return std::exchange(benchmark_key_, kNoBenchmarkKey); }
  bool take_overlay_key() override { return std::exchange(overlay_key_, false); }
  void set_wheel_scrolls(bool scrolls) override { wheel_scrolls_ = scrolls; }
#endif
  int set_fixed_size(int32_t w, int32_t h) override {
#if defined(BIFROST_USE_SDL3)
    if (!window_) return -ENODEV;
    if (w <= 0 || h <= 0) return -EINVAL;
    fixed_w_ = open_panel_w_ = w; fixed_h_ = open_panel_h_ = h;
    panel_resolution::scale(fixed_w_, fixed_h_, resolution_);  // the Resolution setting: the panel's own pixel size
    // The window is free to take any shape: a compositor tiles it to a half or a corner, and a locked aspect ratio forbids
    // those sizes (a game could then only be maximized or left at its opening size). Nothing is stretched: every layer is
    // scaled by one factor and centred (g_fit, refreshed by update_ratio on each size change), the app is told its panel's
    // size, not the window's, and touch is mapped back through the same fit. Clear any lock an earlier call set.
    sdl_.SetWindowAspectRatio(window_, 0.0f, 0.0f);
    int32_t pixel_w, pixel_h;
    update_ratio(pixel_w, pixel_h);
    return 0;
#else
    (void)w; (void)h;
    return -ENOTSUP;
#endif
  }
  int set_orientation(int32_t axis) override {
#if defined(BIFROST_USE_SDL3)
    if (!window_) return -ENODEV;
    if (axis < 0 || axis > 2) return -EINVAL;
    int32_t w = fixed_w_ ? fixed_w_ : width_;
    int32_t h = fixed_h_ ? fixed_h_ : height_;
    const float previous = !fixed_w_ && orientation_axis_ ? float(w) / float(h) : 0.0f;   // the lock now in force
    if (axis && ((axis == 2) != (w > h))) std::swap(w, h);
    // A fixed-size app is the virtual panel. Turned to the shape it opened in, it has exactly that size again (a window
    // that opened maximised has the desktop's shape, not the phone's). Turned the other way, it has the phone panel's
    // shape (the size asked for at open, in desktop units) limited by the work area the open revealed, not the current
    // pixels swapped (which shrink with every rotation) and not whatever size the user gave the window (the fit
    // letterboxes the panel into that).
    if (axis && fixed_w_ && (open_panel_w_ > open_panel_h_) == (axis == 2)) {
      w = open_panel_w_; h = open_panel_h_;
    } else if (axis && fixed_w_ && panel_long_ > 0) {
      const double ratio = ratio_->load();
      const double panel_w = axis == 2 ? panel_long_ : panel_short_, panel_h = axis == 2 ? panel_short_ : panel_long_;
      const double shrink = std::min({1.0, area_w_ / panel_w, area_h_ / panel_h});
      w = std::max<int32_t>(1, int32_t(std::lround(std::lround(panel_w * shrink) * ratio)));
      h = std::max<int32_t>(1, int32_t(std::lround(std::lround(panel_h * shrink) * ratio)));
    }
    // A resizable app that asks for an orientation keeps its window in that shape, also when the compositor fits a rotated
    // window onto a shorter desktop; releasing the request restores free resizing. A fixed-size app is the virtual panel:
    // its window takes any shape and the fit centres the panel in it, so there is no lock to snap or tile against.
    const float aspect = axis && !fixed_w_ ? float(w) / float(h) : 0.0f;
    if (!sdl_.SetWindowAspectRatio(window_, aspect, aspect) && aspect > 0.0f) return fail("window orientation");
    if (!axis) { orientation_axis_ = 0; return 0; }
    // The host window belongs to the user: a client cannot place it on Wayland, so one that grows on a rotation can reach
    // past the screen. A fixed-size app's panel turns inside the window as it is. The first request is part of opening
    // (a splash with no orientation of its own opens landscape), and the Rotation setting asks for a reshape each time.
    const bool held = sdl_.GetWindowFlags(window_) & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MAXIMIZED);
    if (held && !fixed_w_) {
      // Nothing can turn such a window, and its display is the window: the app keeps the size it has, and the shape it asked
      // for holds once the user takes the window out of that state.
      orientation_axis_ = axis;
      oriented_ = true;
      return 0;
    }
    int error = resize(w, h, !fixed_w_ || ((reshape_on_rotation_ || !oriented_) && !held));
    if (error) {
      sdl_.SetWindowAspectRatio(window_, previous, previous);
      return error;
    }
    if (fixed_w_) {
      fixed_w_ = w; fixed_h_ = h;
      panel_resolution::scale(fixed_w_, fixed_h_, resolution_);  // the panel keeps its resolution when it turns
      int32_t pixel_w, pixel_h;
      update_ratio(pixel_w, pixel_h);  // refit the layers to the new panel
    }
    orientation_axis_ = axis;
    oriented_ = true;
    return 0;
#else
    (void)axis;
    return -ENOTSUP;
#endif
  }
  bool pixel_size(int32_t &w, int32_t &h) override {
#if defined(BIFROST_USE_SDL3)
    if (!window_ || !update_ratio(w, h)) return false;
    if (fixed_w_) { w = fixed_w_; h = fixed_h_; }
    return true;
#else
    (void)w; (void)h;
    return false;
#endif
  }
  bool display_pixel_size(int32_t &w, int32_t &h) override {
#if defined(BIFROST_USE_SDL3)
    // Display bounds are in desktop units; the window's pixel density
    // converts them as it does the window's own size.
    SDL_Rect bounds{};
    const SDL_DisplayID display = window_ ? sdl_.GetDisplayForWindow(window_) : 0;
    const double ratio = ratio_->load();
    if (!display || !sdl_.GetDisplayBounds(display, &bounds) || bounds.w <= 0 || bounds.h <= 0 ||
        ratio <= 0)
      return false;
    w = static_cast<int32_t>(std::lround(bounds.w * ratio));
    h = static_cast<int32_t>(std::lround(bounds.h * ratio));
    return true;
#else
    (void)w; (void)h;
    return false;
#endif
  }
  double display_refresh_hz() override {
#if defined(BIFROST_USE_SDL3)
    const SDL_DisplayID display = window_ ? sdl_.GetDisplayForWindow(window_) : 0;
    const SDL_DisplayMode *mode = display ? sdl_.GetCurrentDisplayMode(display) : nullptr;
    return mode ? mode->refresh_rate : 0;  // 0.0f when SDL does not know it
#else
    return 0;
#endif
  }
  double pixel_density() override {
#if defined(BIFROST_USE_SDL3)
    return ratio_->load();
#else
    return 1.0;
#endif
  }
  void set_title(const char *title) override {
#if defined(BIFROST_USE_SDL3)
    if (window_) sdl_.SetWindowTitle(window_, title);
#else
    (void)title;
#endif
  }
  bool set_icon(const uint8_t *rgba, int32_t width, int32_t height) override {
#if defined(BIFROST_USE_SDL3)
    if (!window_) return false;
    // SDL copies the icon; the guest buffer and temporary surface can expire.
    auto *surface = sdl_.CreateSurfaceFrom(width, height, SDL_PIXELFORMAT_RGBA32,
                                           const_cast<uint8_t *>(rgba), width * 4);
    if (!surface) return false;
    bool result = sdl_.SetWindowIcon(window_, surface);
    sdl_.DestroySurface(surface);
    return result;
#else
    (void)rgba; (void)width; (void)height;
    return false;
#endif
  }
  ~SdlAndroidWindowBackend() override { close(); }
  const char *name() const noexcept override { return "sdl3-egl"; }
  int system_theme() override {
#if defined(BIFROST_USE_SDL3)
    return window_ ? static_cast<int>(sdl_.GetSystemTheme()) : 0;
#else
    return 0;
#endif
  }
  int open(const char *title, int32_t width, int32_t height) override {
    if (!title || width <= 0 || height <= 0) return -EINVAL;
#if defined(BIFROST_USE_SDL3)
    if (window_) return -EBUSY;
    if (!sdl_.load()) return -ENOSYS;
    sdl_.SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    sdl_.SetHint(SDL_HINT_VIDEO_ALLOW_SCREENSAVER, "1");  // not every app is a game: set_awake asks when it must stay on
    if (!sdl_.InitSubSystem(SDL_INIT_VIDEO)) return fail("video initialization");
    // How this app's window was when it last closed. A maximised one opens maximised, before the app starts, so the app's
    // first size is the one it keeps: a game that lays out its first screen once (Cocos2d-x) or is not resizable (its panel
    // is the opening size) is never told a second one. A portrait window opens in its own shape and is maximised afterwards
    // (restore_size), so its panel stays a phone's. Any other remembered size is applied there too.
    size_path_.clear();
    size_pending_ = saved_maximized_ = false;
    saved_w_ = width; saved_h_ = height;
    if (const char *state = std::getenv("BIFROST_ANDROID_WINDOW_STATE")) {
      size_path_ = state;
      size_pending_ = remembered_size::load(size_path_, saved_w_, saved_h_, saved_maximized_);
    }
    const bool maximize = saved_maximized_ && width > height;
    auto props = sdl_.CreateProperties();
    if (!props) { sdl_.QuitSubSystem(SDL_INIT_VIDEO); return fail("window properties"); }
    bool configured = sdl_.SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, title) &&
        // A maximised window's own size is the one it returns to.
        sdl_.SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, maximize ? saved_w_ : width) &&
        sdl_.SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, maximize ? saved_h_ : height) &&
        sdl_.SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_RESIZABLE_BOOLEAN, true) &&
        sdl_.SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_MAXIMIZED_BOOLEAN, maximize) &&
        sdl_.SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_EXTERNAL_GRAPHICS_CONTEXT_BOOLEAN, true) &&
        // Buffers at the display's native pixel density; SDL scales the
        // surface back to the requested desktop size (Wayland viewport or
        // buffer scale). Without it a scaled compositor upsamples the window.
        sdl_.SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN,
                                !sys_dbg().android_logical_pixels);
    window_ = configured ? sdl_.CreateWindowWithProperties(props) : nullptr;
    sdl_.DestroyProperties(props);
    if (!window_) { sdl_.QuitSubSystem(SDL_INIT_VIDEO); return fail("window creation"); }
    sdl_.AddEventWatch(watch_window, this);
    sdl_.SetX11EventHook(watch_x11, this);  // never called on Wayland
    declare_window_geometry();
    if (!update_ratio(width_, height_)) { close(); return fail("window size query"); }
    panel_long_ = std::max(width, height); panel_short_ = std::min(width, height);
    open_panel_w_ = open_panel_h_ = 0;
    area_w_ = area_h_ = INT32_MAX;
    oriented_ = false;
    if (maximize && opened_maximized()) {
      size_pending_ = false;  // nothing left to restore
    } else {
      if (maximize) { sdl_.SetWindowSize(window_, width, height); sdl_.SyncWindow(window_); update_ratio(width_, height_); }
      if (fit_new_window(width, height)) update_ratio(width_, height_);
    }
    start_picture_ = StartPicture::load(std::getenv("BIFROST_ANDROID_START_PICTURE"));
    start_layers_ms_ = 0;
    if (start_picture_) show_start_picture();
    const char *rotation = std::getenv("BIFROST_ANDROID_ROTATION");
    reshape_on_rotation_ = rotation && !std::strcmp(rotation, "reshape");
    const char *background = std::getenv("BIFROST_ANDROID_RUN_IN_BACKGROUND");
    run_in_background_ = background && !std::strcmp(background, "1");
    resolution_ = panel_resolution::parse(std::getenv("BIFROST_ANDROID_RESOLUTION"));
    // Gamepads are optional: SDL reports the connected ones as added events.
    const char *wheel = std::getenv("BIFROST_ANDROID_WHEEL");
    const std::string_view wheel_name = wheel ? wheel : "";
    wheel_ = wheel_name == "scroll" ? Wheel::Scroll : wheel_name == "zoom" ? Wheel::Zoom : wheel_name == "drag" ? Wheel::Drag : Wheel::Auto;
    gamepads_ready_ = sdl_.InitSubSystem(SDL_INIT_GAMEPAD);
    if (!gamepads_ready_) std::fprintf(stderr, "[android-window] no gamepads: %s\n", sdl_.GetError());
    dark_ = sdl_.GetSystemTheme() == SDL_SYSTEM_THEME_DARK;
    return 0;
#else
    return -ENOSYS;
#endif
  }
  void close() noexcept override {
#if defined(BIFROST_USE_SDL3)
    popups_.clear();
    backdrop_.reset();
    start_picture_.reset();
    start_layer_ = 0;
    clear_binding();
    if (x11_) x11_->close();
    x11_.reset();
    mouse_fingers_ = 0;
    visible_ = true;
    dark_ = false;
    clipboard_stale_ = false;
    gestures_ = {};
    pending_.clear();
    {
      std::lock_guard<std::mutex> lock(pads_mu_);
      for (Pad &pad : pads_) sdl_.CloseGamepad(pad.handle);  // stops its motors
      pads_.clear();
      focused_ = false;
    }
    gamepad_.clear();
    if (gamepads_ready_) sdl_.QuitSubSystem(SDL_INIT_GAMEPAD);
    gamepads_ready_ = false;
    if (window_) {
      save_size();
      // Leave the pointer as the desktop had it, and free the cursors before SDL quits (quitting
      // frees SDL's own list, so a later DestroyCursor would be a second free).
      if (cursor_hidden_ || pad_hid_cursor_) sdl_.ShowCursor();
      cursor_hidden_ = pad_hid_cursor_ = false;
      for (SDL_Cursor *&shape : cursors_) {
        if (shape) sdl_.DestroyCursor(shape);
        shape = nullptr;
      }
      sdl_.RemoveEventWatch(watch_window, this);
      sdl_.SetX11EventHook(nullptr, nullptr);
      sdl_.DestroyWindow(window_);
      window_ = nullptr;
      sdl_.QuitSubSystem(SDL_INIT_VIDEO);
    }
#endif
  }
  int resize(int32_t width, int32_t height, bool resize_host) override {
    if (width <= 0 || height <= 0) return -EINVAL;
#if defined(BIFROST_USE_SDL3)
    // Commit buffer geometry only after the host accepts the operation.
    if (resize_host && window_) {
      int pixel_w = 0, pixel_h = 0, logical_w = 0, logical_h = 0;
      if (!sdl_.GetWindowSizeInPixels(window_, &pixel_w, &pixel_h) ||
          !sdl_.GetWindowSize(window_, &logical_w, &logical_h) ||
          pixel_w <= 0 || pixel_h <= 0 || logical_w <= 0 || logical_h <= 0)
        return fail("window size query");
      // SDL_SetWindowSize uses logical coordinates. The adapter's geometry
      // and native EGL wrapper use pixels, including on scaled displays.
      int requested_w = static_cast<int>((int64_t(width) * logical_w + pixel_w - 1) / pixel_w);
      int requested_h = static_cast<int>((int64_t(height) * logical_h + pixel_h - 1) / pixel_h);
      if ((requested_w != logical_w || requested_h != logical_h) &&
          !sdl_.SetWindowSize(window_, requested_w, requested_h))
        return fail("window resize");
    }
    if (wl_window_) wl_fns_->resize(wl_window_, width, height, 0, 0);
    if (x11_content_) x11_->place(x11_content_, 0, 0, width, height, width, height);
    width_ = width; height_ = height;
    if (window_ && backdrop_.active()) refresh_backdrop();
    if (window_ && start_layer_) show_start_picture();
#else
    (void)resize_host;
#endif
    return 0;
  }
  bool swap_waits_for_desktop() override {
#if defined(BIFROST_USE_SDL3)
    return wl_window_ != nullptr;  // made by binding(), before EGL can have a surface
#else
    return false;
#endif
  }
  AndroidWindowBinding binding() override {
#if defined(BIFROST_USE_SDL3)
    if (!window_) return {};
    if (binding_.window) return binding_;
    auto props = sdl_.GetWindowProperties(window_);
    auto display = sdl_.GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr);
    auto surface = sdl_.GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr);
    if (display && surface) {
      wl_fns_ = std::make_unique<WlEglFns>();
      if (wl_fns_->create) wl_window_ = wl_fns_->create(surface, width_, height_);
      if (wl_window_) binding_ = {reinterpret_cast<uint64_t>(wl_window_), display};
    } else if (x11_layers()) {
      // The bottom layer, not the window itself: what draws into that would overwrite the layers above it.
      x11_content_ = x11_->add_bottom();
      x11_->place(x11_content_, 0, 0, width_, height_, width_, height_);
      if (auto window = x11_->window(x11_content_, true)) binding_ = {window, this->display()};
    }
    if (!binding_.window) clear_binding(); // Later calls may recover.
    return binding_;
#else
    return {};
#endif
  }
  // Without making the main window's own content, which an app that shows only surfaces never has.
  void *display() override {
#if defined(BIFROST_USE_SDL3)
    if (window_) {
      const auto props = sdl_.GetWindowProperties(window_);
      if (void *x11 = sdl_.GetPointerProperty(props, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr)) return x11;
      if (unseen()) return offscreen_display().handle;
    }
#endif
    return binding().display;
  }
  std::unique_ptr<AndroidWindowBackend> create_surface(int32_t width, int32_t height) override {
#if defined(BIFROST_USE_SDL3)
    if (!window_) return {};
    if (!start_layers_ms_) start_layers_ms_ = monotonic_ms();
    // Window layers stay above SurfaceViews, including a surface created
    // after its window was already drawn.
    uintptr_t below = popups_.empty() ? 0 : popups_.begin()->second->native_layer();
    auto props = sdl_.GetWindowProperties(window_);
    auto display = static_cast<wl_display*>(sdl_.GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr));
    auto parent = static_cast<wl_surface*>(sdl_.GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr));
    if (display && parent) {
      auto layer = std::make_unique<WaylandSurfaceBackend>(display, parent, width, height, ratio_, below);
      if (layer->binding().window) { refresh_backdrop(); return layer; }
    } else if (x11_layers()) {
      auto layer = std::make_unique<X11SurfaceBackend>(x11_, width, height, this->display(), below);
      if (layer->layer()) return layer;
    } else if (unseen()) {
      return std::make_unique<UnseenSurfaceBackend>(width, height);
    }
#endif
    return {};
  }
  std::unique_ptr<AndroidWindowBackend> create_offscreen(int32_t width, int32_t height) override {
#if defined(BIFROST_USE_SDL3)
    if (!window_) return {};
    auto props = sdl_.GetWindowProperties(window_);
    if (void *wayland = sdl_.GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr))
      return make_offscreen_window({NativeDisplay::Kind::Wayland, wayland}, width, height);
    if (unseen()) return make_offscreen_window(offscreen_display(), width, height);
    return make_offscreen_window({NativeDisplay::Kind::X11,
                                  sdl_.GetPointerProperty(props, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr)}, width, height);
#else
    (void)width; (void)height;
    return {};
#endif
  }
  int show_popup(uint32_t id, int32_t x, int32_t y, int32_t w, int32_t h,
                 const uint32_t *argb) override {
    return popup_layer_show(id, x, y, w, h, argb, nullptr);
  }
  int update_popup(uint32_t id, int32_t x, int32_t y, int32_t w, int32_t h, const uint32_t *argb,
                   int32_t cx, int32_t cy, int32_t cw, int32_t ch, int32_t rgba_stride) override {
    const PixelBox changed = PixelBox::of(cx, cy, cw, ch);
    return popup_layer_show(id, x, y, w, h, argb, &changed, rgba_stride);
  }
  int popup_layer_show(uint32_t id, int32_t x, int32_t y, int32_t w, int32_t h, const uint32_t *argb,
                       const PixelBox *changed, int32_t rgba_stride = 0) {
#if defined(BIFROST_USE_SDL3)
    if (!window_) return -ENODEV;
    auto &layer = popups_[id];
    if (!layer) {
      auto props = sdl_.GetWindowProperties(window_);
      auto display = static_cast<wl_display *>(
          sdl_.GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr));
      auto parent = static_cast<wl_surface *>(
          sdl_.GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr));
      if (display && parent) {
        auto popup = std::make_unique<WaylandPixels>(display, parent, ratio_);
        if (popup->ready()) layer = std::move(popup);
      } else if (x11_layers()) {
        auto popup = std::make_unique<X11Pixels>(x11_);
        if (popup->ready()) layer = std::move(popup);
      } else if (unseen()) {
        layer = std::make_unique<UnseenPixels>();
      }
      if (!layer) { popups_.erase(id); return -ENOTSUP; }
    }
    return layer->show(x, y, w, h, argb, changed, rgba_stride);
#else
    (void)id; (void)x; (void)y; (void)w; (void)h; (void)argb; (void)changed; (void)rgba_stride;
    return -ENOTSUP;
#endif
  }
  void remove_popup(uint32_t id) override {
#if defined(BIFROST_USE_SDL3)
    popups_.erase(id);
#else
    (void)id;
#endif
  }
#if defined(BIFROST_USE_SDL3)
  uintptr_t popup_layer(uint32_t id) const override {
    const auto popup = popups_.find(id);
    return popup == popups_.end() ? 0 : popup->second->native_layer();
  }
  int place_popup_below(uint32_t id, uintptr_t sibling) override {
    const auto popup = popups_.find(id);
    if (popup == popups_.end() || !sibling) return -ENODEV;
    popup->second->below(sibling);
    return 0;
  }
#endif
  int set_text_input(bool active, int32_t x, int32_t y, int32_t w, int32_t h) override {
#if defined(BIFROST_USE_SDL3)
    if (!window_) return -ENODEV;
    if (active) {
      // The anchor is in surface pixels; SDL wants window coordinates.
      const double scale = std::max(0.01, ratio_->load());
      const double fit = g_fit.scale.load();
      SDL_Rect area{static_cast<int>((x * fit + g_fit.x.load()) / scale), static_cast<int>((y * fit + g_fit.y.load()) / scale),
                    std::max(1, static_cast<int>(w * fit / scale)), std::max(1, static_cast<int>(h * fit / scale))};
      sdl_.SetTextInputArea(window_, &area, 0);
      if (!sdl_.StartTextInput(window_)) return fail("StartTextInput");
      text_active_ = true;
      if (!sys_dbg().text_script.empty() && script_.empty()) load_script();
      return 0;
    }
    text_active_ = false;
    text_.clear();
    text_reports_ = 0;
    sdl_.StopTextInput(window_);
    return 0;
#else
    (void)active; (void)x; (void)y; (void)w; (void)h;
    return -ENOTSUP;
#endif
  }
  int poll_text(AndroidWindowText &text) override {
    text = {};
#if defined(BIFROST_USE_SDL3)
    if (text_.empty()) return 0;
    text = text_.front();
    text_.pop_front();
    return 1;
#else
    return 0;
#endif
  }
  int poll_gamepad(AndroidWindowGamepad &pad) override {
    pad = {};
#if defined(BIFROST_USE_SDL3)
    if (gamepad_.empty()) return 0;
    pad = gamepad_.front();
    gamepad_.pop_front();
    return 1;
#else
    return 0;
#endif
  }
  int rumble_gamepad(uint32_t device, uint8_t strong, uint8_t weak, uint32_t duration_ms) override {
#if defined(BIFROST_USE_SDL3)
    std::lock_guard<std::mutex> lock(pads_mu_);
    auto pad = std::find_if(pads_.begin(), pads_.end(), [&](const Pad &p) { return p.device == device; });
    if (pad == pads_.end()) return -ENODEV;
    if (!pad->rumbles) return -ENOTSUP;
    if ((strong || weak) && !focused_) return -EACCES;
    return sdl_.RumbleGamepad(pad->handle, static_cast<Uint16>(strong * 257), static_cast<Uint16>(weak * 257), duration_ms) ? 0 : -EIO;
#else
    (void)device; (void)strong; (void)weak; (void)duration_ms;
    return -ENOTSUP;
#endif
  }
  int poll(AndroidWindowEvent &out) override {
    out = {};
#if defined(BIFROST_USE_SDL3)
    if (!window_) return 0;
    gesture_out_.clear();
    gestures_.tick(static_cast<uint64_t>(monotonic_ms()), gesture_out_);
    pending_.insert(pending_.end(), gesture_out_.begin(), gesture_out_.end());
    tick_cursor(monotonic_ms());
    follow_start_picture();
    // Synthetic fingers of a wheel gesture go out in order, ahead of the event that came after them.
    if (pending_.empty()) {
      const int result = poll_sdl(out);
      if (pending_.empty()) return result;
      if (result == 1) pending_.push_back(out);
    }
    out = pending_.front();
    pending_.pop_front();
    return 1;
#else
    return 0;
#endif
  }
private:
#if defined(BIFROST_USE_SDL3)
  int poll_sdl(AndroidWindowEvent &out) {
    out = {};
    if (text_reports_ > 0) {  // the rest of a long commit, before any later event
      --text_reports_;
      out.type = BIFROST_WINDOW_TEXT;
      out.time_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count();
      return 1;
    }
    run_script();
    restore_size();
    follow_focus();
    SDL_Event e;
    const auto id = sdl_.GetWindowID(window_);
    if (sys_dbg().input_trace) {
      const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count();
      if (now - last_pump_log_ms_ >= 2000) {
        std::fprintf(stderr, "[android-window] pump mono_ms=%lld window=%u size=%dx%d\n",
                     static_cast<long long>(now), id, width_, height_);
        last_pump_log_ms_ = now;
      }
    }
    // SDL timestamps count from SDL initialization; the plugin ABI and
    // Android (System.nanoTime) use CLOCK_MONOTONIC, i.e. steady_clock.
    const int64_t sdl_to_monotonic_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count() -
        static_cast<int64_t>(sdl_.GetTicksNS());
    // Bound discarded events as well as delivered ones.
    for (unsigned i = 0; i < 256 && sdl_.PollEvent(&e); ++i) {
      out = {};
      out.time_ms = std::max<int64_t>(
          0, (static_cast<int64_t>(e.common.timestamp) + sdl_to_monotonic_ns) / 1000000);
      if (sys_dbg().input_trace && e.type >= SDL_EVENT_WINDOW_FIRST &&
          e.type <= SDL_EVENT_WINDOW_LAST && e.window.windowID == id) {
        const char *name = "other";
        switch (e.type) {
        case SDL_EVENT_WINDOW_SHOWN: name = "shown"; break;
        case SDL_EVENT_WINDOW_HIDDEN: name = "hidden"; break;
        case SDL_EVENT_WINDOW_EXPOSED: name = "exposed"; break;
        case SDL_EVENT_WINDOW_MINIMIZED: name = "minimized"; break;
        case SDL_EVENT_WINDOW_RESTORED: name = "restored"; break;
        case SDL_EVENT_WINDOW_OCCLUDED: name = "occluded"; break;
        case SDL_EVENT_WINDOW_FOCUS_GAINED: name = "focus-gained"; break;
        case SDL_EVENT_WINDOW_FOCUS_LOST: name = "focus-lost"; break;
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED: name = "pixel-size-changed"; break;
        case SDL_EVENT_WINDOW_CLOSE_REQUESTED: name = "close-requested"; break;
        }
        std::fprintf(stderr, "[android-window] event sdl_ms=%lld window=%u name=%s type=0x%x data=%d,%d\n",
                     static_cast<long long>(out.time_ms), id, name,
                     static_cast<unsigned>(e.type), e.window.data1, e.window.data2);
      }
      if (sys_dbg().input_trace) trace_press(e, out.time_ms);
      if (e.type >= SDL_EVENT_WINDOW_FIRST && e.type <= SDL_EVENT_WINDOW_LAST && e.window.windowID == id)
        commit_window_state();
      if (e.type == SDL_EVENT_QUIT) { out.type = BIFROST_WINDOW_CLOSE; return 1; }
      if (e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED && e.window.windowID == id) {
        save_size();  // now: a game may kill its own process while it closes, and close() then never runs
        stop_motors();
        out.type = BIFROST_WINDOW_CLOSE; return 1;
      }
      // The desktop clipboard may have changed: Wayland offers it to a window as it gains focus, and a change made
      // while focused arrives as an update (our own sets are marked as ours). poll_clipboard reads it.
      if (e.type == SDL_EVENT_CLIPBOARD_UPDATE) {
        clipboard_stale_ = clipboard_stale_ || !e.clipboard.owner;
        clipboard_own_ = clipboard_own_ && e.clipboard.owner;
        continue;
      }
      if (e.type == SDL_EVENT_WINDOW_FOCUS_GAINED && e.window.windowID == id) clipboard_stale_ = true;
      if (gamepad_event(e, id, out.time_ms)) {
        if (pending_.empty()) continue;
        out = {};
        return 0;
      }
      if (gesture_event(e, id, out.time_ms)) {
        if (pending_.empty()) continue;
        out = {};
        return 0;
      }
      // A new scale or desktop size need not change the pixel size. Refit the existing surfaces without an app resize.
      if ((e.type == SDL_EVENT_WINDOW_RESIZED || e.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED) &&
          e.window.windowID == id) {
        int32_t pixel_w, pixel_h;
        update_ratio(pixel_w, pixel_h);
        continue;
      }
      // Also sent when the window moves to a display with another scale.
      if (e.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED && e.window.windowID == id) {
        if (e.window.data1 <= 0 || e.window.data2 <= 0) continue;
        int32_t pixel_w, pixel_h;
        // A size the window has left again (one step of opening maximised) is no news: its last event follows.
        if (update_ratio(pixel_w, pixel_h) && (e.window.data1 != pixel_w || e.window.data2 != pixel_h)) continue;
        out.type = BIFROST_WINDOW_RESIZE;
        out.width = fixed_w_ ? fixed_w_ : e.window.data1;
        out.height = fixed_w_ ? fixed_h_ : e.window.data2; return 1;
      }
      // The desktop's colour scheme changed: report light or dark once per change. SDL answers unknown when it cannot
      // tell, which changes nothing.
      if (e.type == SDL_EVENT_SYSTEM_THEME_CHANGED) {
        const SDL_SystemTheme theme = sdl_.GetSystemTheme();
        if (theme == SDL_SYSTEM_THEME_UNKNOWN || (theme == SDL_SYSTEM_THEME_DARK) == dark_) continue;
        dark_ = theme == SDL_SYSTEM_THEME_DARK;
        out.type = BIFROST_WINDOW_THEME;
        out.action = dark_ ? 1 : 0;
        return 1;
      }
      // Shown, hidden, minimised, restored, covered or uncovered: report the window's state now, once per change.
      // X11 sends minimised and restored; Wayland has no minimise event, a compositor suspends the window instead
      // (SDL's occluded, then exposed). Reading the flags here, not the event, keeps a burst consistent.
      // An app that keeps running in the background is told only of a window that it or the library hid: the desktop's
      // minimised and covered are one state on Wayland, so the setting covers both.
      if ((e.type == SDL_EVENT_WINDOW_SHOWN || e.type == SDL_EVENT_WINDOW_HIDDEN ||
           e.type == SDL_EVENT_WINDOW_MINIMIZED || e.type == SDL_EVENT_WINDOW_RESTORED ||
           e.type == SDL_EVENT_WINDOW_OCCLUDED || e.type == SDL_EVENT_WINDOW_EXPOSED) && e.window.windowID == id) {
        const SDL_WindowFlags away = run_in_background_ ? SDL_WINDOW_HIDDEN
            : SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED | SDL_WINDOW_OCCLUDED;
        const bool visible = !(sdl_.GetWindowFlags(window_) & away);
        if (visible == visible_) continue;
        visible_ = visible;
        out.type = BIFROST_WINDOW_VISIBILITY;
        out.action = visible ? 1 : 0;
        return 1;
      }
      if ((e.type == SDL_EVENT_TEXT_INPUT || e.type == SDL_EVENT_TEXT_EDITING) && text_active_) {
        const bool commit = e.type == SDL_EVENT_TEXT_INPUT;
        if ((commit ? e.text.windowID : e.edit.windowID) != id) continue;
        const unsigned queued = queue_text(commit ? BIFROST_WINDOW_TEXT_COMMIT : BIFROST_WINDOW_TEXT_COMPOSING,
                                           commit ? e.text.text : e.edit.text);
        if (!queued) continue;
        text_reports_ += queued - 1;
        out.type = BIFROST_WINDOW_TEXT;
        return 1;
      }
      // F11 toggles fullscreen, as in a Linux game or browser. The window host owns the key, so the app never sees it.
      if ((e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_KEY_UP) && e.key.windowID == id &&
          e.key.scancode == SDL_SCANCODE_F11) {
        if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat) toggle_fullscreen();
        continue;
      }
      // F9 records a benchmark (Graphics/Display/Benchmark.hpp), with Shift a profile; the window host owns this key too.
      if ((e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_KEY_UP) && e.key.windowID == id &&
          e.key.scancode == SDL_SCANCODE_F9) {
        if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat) press_benchmark_key(e.key.mod & SDL_KMOD_SHIFT ? kProfileKey : kBenchmarkKey);
        continue;
      }
      // F10 shows or hides the performance figures (Graphics/Display/WindowStats.hpp); the window host's as well.
      if ((e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_KEY_UP) && e.key.windowID == id &&
          e.key.scancode == SDL_SCANCODE_F10) {
        if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat) overlay_key_ = !overlay_key_;  // twice is not at all
        continue;
      }
      if ((e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_KEY_UP) && e.key.windowID == id) {
        if (key_became_text(e)) continue;
        int key = android_key(e.key.scancode);
        if (!key) continue;
        out.type = BIFROST_WINDOW_KEY; out.key_code = key;
        out.scan_code = e.key.raw;
        out.action = e.type == SDL_EVENT_KEY_DOWN ? 0 : 1;
        out.repeat_count = e.key.repeat ? 1 : 0;
        if (e.key.mod & SDL_KMOD_SHIFT) out.meta_state |= 1;
        if (e.key.mod & SDL_KMOD_ALT) out.meta_state |= 2;
        if (e.key.mod & SDL_KMOD_CTRL) out.meta_state |= 0x1000;
        if (e.key.mod & SDL_KMOD_GUI) out.meta_state |= 0x10000;
        if (e.key.mod & SDL_KMOD_CAPS) out.meta_state |= 0x100000;
        return 1;
      }
      // Android's InputReader synthesizes BACK/FORWARD key events from a
      // mouse's back/forward buttons (synthesizeButtonKeys).
      if ((e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_MOUSE_BUTTON_UP) &&
          e.button.windowID == id &&
          (e.button.button == SDL_BUTTON_X1 || e.button.button == SDL_BUTTON_X2)) {
        out.type = BIFROST_WINDOW_KEY;
        out.key_code = e.button.button == SDL_BUTTON_X1 ? 4 : 125;  // AKEYCODE_BACK/FORWARD
        out.action = e.type == SDL_EVENT_MOUSE_BUTTON_DOWN ? 0 : 1;
        return 1;
      }
      bool pointer = false;
      int pixel_w = 0, pixel_h = 0, logical_w = 0, logical_h = 0;
      if (!sdl_.GetWindowSizeInPixels(window_, &pixel_w, &pixel_h) ||
          !sdl_.GetWindowSize(window_, &logical_w, &logical_h) ||
          pixel_w <= 0 || pixel_h <= 0 || logical_w <= 0 || logical_h <= 0) continue;
      // Touchscreens already report SDL finger events; skip the mouse events
      // SDL synthesizes from them so one finger is not delivered twice.
      if ((e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_MOUSE_BUTTON_UP) &&
          e.button.windowID == id && e.button.which != SDL_TOUCH_MOUSEID &&
          (e.button.button == SDL_BUTTON_LEFT || e.button.button == SDL_BUTTON_RIGHT)) {
        // The left button is the primary finger, which follows the cursor.
        // The right button is a second finger that stays where it went down,
        // so two-finger controls (steer while holding boost) work by mouse.
        out.x = e.button.x; out.y = e.button.y;
        out.pointer_id = e.button.button == SDL_BUTTON_LEFT ? kMouseFinger : kMouseSecondFinger;
        out.action = e.type == SDL_EVENT_MOUSE_BUTTON_DOWN ? 0 : 1;
        out.pressure = out.action == 0 ? 1 : 0; pointer = true;
        if (out.action == 0) mouse_fingers_ |= 1u << out.pointer_id;
        else mouse_fingers_ &= ~(1u << out.pointer_id);
      } else if (e.type == SDL_EVENT_MOUSE_MOTION && e.motion.windowID == id &&
                 e.motion.which != SDL_TOUCH_MOUSEID) {
        out.x = e.motion.x; out.y = e.motion.y;
        // A release this window never saw (focus moved away) would leave
        // that finger down; release it once motion shows the button up.
        const bool right_held = e.motion.state & SDL_BUTTON_RMASK;
        if ((mouse_fingers_ & (1u << kMouseSecondFinger)) && !right_held) {
          mouse_fingers_ &= ~(1u << kMouseSecondFinger);
          out.pointer_id = kMouseSecondFinger;
          out.action = 1; pointer = true;
        } else {
          out.pointer_id = kMouseFinger;
          out.pressure = (e.motion.state & SDL_BUTTON_LMASK) ? 1 : 0;
          if (!out.pressure && (mouse_fingers_ & (1u << kMouseFinger))) {
            mouse_fingers_ &= ~(1u << kMouseFinger);
            out.action = 1;
          } else {
            out.action = out.pressure ? 2 : 7;
          }
          pointer = true;
        }
      } else if ((e.type == SDL_EVENT_FINGER_DOWN || e.type == SDL_EVENT_FINGER_UP ||
                  e.type == SDL_EVENT_FINGER_MOTION) && e.tfinger.windowID == id) {
        out.type = BIFROST_WINDOW_POINTER;
        out.x = (e.tfinger.x * pixel_w - g_fit.x.load()) / g_fit.scale.load();
        out.y = (e.tfinger.y * pixel_h - g_fit.y.load()) / g_fit.scale.load();
        out.pressure = e.tfinger.pressure;
        out.pointer_id = kFirstTouchFinger + static_cast<int32_t>(
            e.tfinger.fingerID % static_cast<SDL_FingerID>(INT32_MAX - kFirstTouchFinger));
        out.action = e.type == SDL_EVENT_FINGER_DOWN ? 0 : e.type == SDL_EVENT_FINGER_UP ? 1 : 2;
        if (sys_dbg().input_trace) trace_pointer(out);
        return 1;
      }
      if (pointer) {
        out.type = BIFROST_WINDOW_POINTER;
        out.x = (out.x * static_cast<float>(pixel_w) / logical_w - g_fit.x.load()) / g_fit.scale.load();
        out.y = (out.y * static_cast<float>(pixel_h) / logical_h - g_fit.y.load()) / g_fit.scale.load();
        if (sys_dbg().input_trace) trace_pointer(out);
        return 1;
      }
    }
    out = {};
    return 0;
  }
  // BIFROST_INPUT_TRACE: a press or release as SDL reports it, for any of our windows, and below what the app is sent for it.
  // A press with no "pointer" line after it was used up or dropped on the way.
  static void trace_press(const SDL_Event &e, int64_t time_ms) {
    if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_MOUSE_BUTTON_UP)
      std::fprintf(stderr, "[android-window] mouse sdl_ms=%lld window=%u button=%u %s at=%.1f,%.1f%s\n",
                   static_cast<long long>(time_ms), e.button.windowID, static_cast<unsigned>(e.button.button),
                   e.type == SDL_EVENT_MOUSE_BUTTON_DOWN ? "down" : "up", e.button.x, e.button.y,
                   e.button.which == SDL_TOUCH_MOUSEID ? " from-touch" : "");
    else if (e.type == SDL_EVENT_FINGER_DOWN || e.type == SDL_EVENT_FINGER_UP)
      std::fprintf(stderr, "[android-window] finger sdl_ms=%lld window=%u %s at=%.4f,%.4f\n",
                   static_cast<long long>(time_ms), e.tfinger.windowID,
                   e.type == SDL_EVENT_FINGER_DOWN ? "down" : "up", e.tfinger.x, e.tfinger.y);
  }
  // A drag's moves are counted, and shown at most every 100 ms.
  void trace_pointer(const AndroidWindowEvent &out) {
    if (out.action > 2) return;
    if (out.action == 0) traced_moves_ = 0;
    if (out.action == 2) {
      ++traced_moves_;
      if (out.time_ms - traced_move_ms_ < 100) return;
      traced_move_ms_ = out.time_ms;
    }
    static constexpr const char *kActions[] = {"down", "up", "move"};
    std::fprintf(stderr, "[android-window] pointer sdl_ms=%lld id=%d %s at=%.1f,%.1f moves=%u\n",
                 static_cast<long long>(out.time_ms), out.pointer_id, kActions[out.action], out.x, out.y, traced_moves_);
  }
  // The cursor in app pixels, as the pointer events report it.
  bool app_point(float x, float y, float &app_x, float &app_y, int &pixel_w, int &pixel_h) {
    int logical_w = 0, logical_h = 0;
    if (!sdl_.GetWindowSizeInPixels(window_, &pixel_w, &pixel_h) ||
        !sdl_.GetWindowSize(window_, &logical_w, &logical_h) ||
        pixel_w <= 0 || pixel_h <= 0 || logical_w <= 0 || logical_h <= 0) return false;
    app_x = (x * static_cast<float>(pixel_w) / logical_w - g_fit.x.load()) / g_fit.scale.load();
    app_y = (y * static_cast<float>(pixel_h) / logical_h - g_fit.y.load()) / g_fit.scale.load();
    return true;
  }
  // A window without focus gets no input from the pads and does not vibrate them either.
  void follow_focus() {
    const bool focused = sdl_.GetWindowFlags(window_) & SDL_WINDOW_INPUT_FOCUS;
    if (focused == focused_) return;
    {
      std::lock_guard<std::mutex> lock(pads_mu_);
      focused_ = focused;
    }
    if (!focused) stop_motors();
  }
  void stop_motors() {
    std::lock_guard<std::mutex> lock(pads_mu_);
    for (Pad &pad : pads_)
      if (pad.rumbles) sdl_.RumbleGamepad(pad.handle, 0, 0, 0);
  }
  // Gamepad events become payloads for poll_gamepad, each announced by a GAMEPAD event queued in pending_.
  // True when the event was used up here. Losing focus releases held buttons and centers axes (Android
  // cancels a focused window's keys; SDL stops reporting the pads) and goes on to the other handlers.
  bool gamepad_event(const SDL_Event &e, SDL_WindowID id, int64_t time_ms) {
    auto announce = [&](const AndroidWindowGamepad &payload) {
      gamepad_.push_back(payload);
      AndroidWindowEvent event{};
      event.type = BIFROST_WINDOW_GAMEPAD;
      event.time_ms = time_ms;
      pending_.push_back(event);
    };
    auto axes = [&](const Pad &pad) {
      AndroidWindowGamepad payload{};
      payload.kind = BIFROST_GAMEPAD_AXES;
      payload.device = pad.device;
      std::copy(std::begin(pad.axes), std::end(pad.axes), payload.axes);
      announce(payload);
    };
    auto find = [&](SDL_JoystickID which) {
      return std::find_if(pads_.begin(), pads_.end(), [&](const Pad &pad) { return pad.device == which; });
    };
    switch (e.type) {
    case SDL_EVENT_MOUSE_MOTION:
      if (pad_hid_cursor_ && e.motion.windowID == id && e.motion.which != SDL_TOUCH_MOUSEID) {
        pad_hid_cursor_ = false;
        if (!cursor_hidden_) sdl_.ShowCursor();
      }
      return false;
    case SDL_EVENT_GAMEPAD_ADDED: {
      if (find(e.gdevice.which) != pads_.end()) return true;
      SDL_Gamepad *handle = sdl_.OpenGamepad(e.gdevice.which);
      if (!handle) return true;
      const bool rumbles = sdl_.GetBooleanProperty(sdl_.GetGamepadProperties(handle), SDL_PROP_GAMEPAD_CAP_RUMBLE_BOOLEAN, false);
      {
        std::lock_guard<std::mutex> lock(pads_mu_);
        pads_.push_back(Pad{handle, e.gdevice.which, {}, 0, rumbles});
      }
      AndroidWindowGamepad payload{};
      payload.kind = BIFROST_GAMEPAD_ADDED;
      payload.device = e.gdevice.which;
      payload.vendor = sdl_.GetGamepadVendor(handle);
      payload.product = sdl_.GetGamepadProduct(handle);
      const char *name = sdl_.GetGamepadName(handle);
      std::snprintf(payload.name, sizeof(payload.name), "%s", name ? name : "Gamepad");
      announce(payload);
      return true;
    }
    case SDL_EVENT_GAMEPAD_REMOVED: {
      auto pad = find(e.gdevice.which);
      if (pad == pads_.end()) return true;
      {
        std::lock_guard<std::mutex> lock(pads_mu_);
        sdl_.CloseGamepad(pad->handle);
        pads_.erase(pad);
      }
      AndroidWindowGamepad payload{};
      payload.kind = BIFROST_GAMEPAD_REMOVED;
      payload.device = e.gdevice.which;
      announce(payload);
      return true;
    }
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP: {
      // The pad cursor first: it may use the button (the game then never sees it) and take back one it already passed on.
      cursor_out_.clear();
      const bool cursor_used = cursor_.button(e.gbutton.button, e.gbutton.down, time_ms, cursor_out_);
      apply_cursor(cursor_out_, time_ms);
      if (cursor_used) return true;
      auto pad = find(e.gbutton.which);
      if (pad == pads_.end()) return true;
      const int hat = e.gbutton.button == SDL_GAMEPAD_BUTTON_DPAD_LEFT || e.gbutton.button == SDL_GAMEPAD_BUTTON_DPAD_RIGHT
          ? BIFROST_GAMEPAD_AXIS_HAT_X
          : e.gbutton.button == SDL_GAMEPAD_BUTTON_DPAD_UP || e.gbutton.button == SDL_GAMEPAD_BUTTON_DPAD_DOWN
          ? BIFROST_GAMEPAD_AXIS_HAT_Y : -1;
      if (hat >= 0) {
        // A hat axis is one direction or the other: the last press wins, its release recenters.
        const bool negative = e.gbutton.button == SDL_GAMEPAD_BUTTON_DPAD_LEFT ||
                              e.gbutton.button == SDL_GAMEPAD_BUTTON_DPAD_UP;
        const float direction = negative ? -1.0f : 1.0f;
        if (e.gbutton.down) { pad->axes[hat] = direction; pad_hides_pointer(); }
        else if (pad->axes[hat] == direction) pad->axes[hat] = 0.0f;
        else return true;
        axes(*pad);
        return true;
      }
      const int key = android_gamepad_key(e.gbutton.button);
      if (!key) return true;
      const uint32_t bit = 1u << e.gbutton.button;
      if (e.gbutton.down == ((pad->held & bit) != 0)) return true;
      pad->held ^= bit;
      if (e.gbutton.down) pad_hides_pointer();
      AndroidWindowGamepad payload{};
      payload.kind = BIFROST_GAMEPAD_BUTTON;
      payload.device = pad->device;
      payload.key_code = key;
      payload.action = e.gbutton.down ? 0 : 1;
      announce(payload);
      return true;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
      if (cursor_.axis(e.gaxis.axis, e.gaxis.value)) return true;   // the left stick and triggers, while the cursor is on
      auto pad = find(e.gaxis.which);
      static const int kSlots[] = {
          BIFROST_GAMEPAD_AXIS_X, BIFROST_GAMEPAD_AXIS_Y, BIFROST_GAMEPAD_AXIS_Z, BIFROST_GAMEPAD_AXIS_RZ,
          BIFROST_GAMEPAD_AXIS_LTRIGGER, BIFROST_GAMEPAD_AXIS_RTRIGGER};  // SDL_GamepadAxis order
      if (pad == pads_.end() || e.gaxis.axis >= std::size(kSlots)) return true;
      const float value = android_gamepad_axis(e.gaxis.value);
      float &slot = pad->axes[kSlots[e.gaxis.axis]];
      if (slot == value) return true;
      const bool stick = e.gaxis.axis != SDL_GAMEPAD_AXIS_LEFT_TRIGGER && e.gaxis.axis != SDL_GAMEPAD_AXIS_RIGHT_TRIGGER;
      if (stick && stick_drift(value, slot)) return true;
      slot = value;
      // Past half way, like ViewRootImpl's d-pad threshold: a resting stick's drift is not play.
      if (std::fabs(value) >= 0.5f) pad_hides_pointer();
      axes(*pad);
      return true;
    }
    case SDL_EVENT_WINDOW_FOCUS_LOST:
      if (e.window.windowID != id) return false;
      for (Pad &pad : pads_) {
        for (int button = 0; pad.held; ++button) {
          const uint32_t bit = 1u << button;
          if (!(pad.held & bit)) continue;
          pad.held &= ~bit;
          AndroidWindowGamepad payload{};
          payload.kind = BIFROST_GAMEPAD_BUTTON;
          payload.device = pad.device;
          payload.key_code = android_gamepad_key(button);
          payload.action = 1;
          announce(payload);
        }
        if (std::any_of(std::begin(pad.axes), std::end(pad.axes), [](float v) { return v != 0.0f; })) {
          std::fill(std::begin(pad.axes), std::end(pad.axes), 0.0f);
          axes(pad);
        }
      }
      return false;
    default:
      return false;
    }
  }
  // Playing with a pad hides the host pointer, as Steam does, and so does the pad cursor (its picture is the pointer then,
  // whatever pad drives it); the mouse brings it back. An app's own hidden pointer (set_cursor) stays hidden either way.
  void pad_hides_pointer() {
    if (pad_hid_cursor_ || cursor_hidden_) return;
    if (sdl_.HideCursor()) pad_hid_cursor_ = true;
  }
  // The pad cursor's moves: the pointer events a mouse makes (so the app sees ordinary touch), the picture, and a button the
  // game must now see released. The panel it lives in is the fixed size of an app that has one, else the window's pixels.
  void tick_cursor(int64_t now_ms) {
    if (!cursor_.active() && !cursor_visible_) return;
    int32_t w = fixed_w_, h = fixed_h_;
    if (!w && !sdl_.GetWindowSizeInPixels(window_, &w, &h)) return;
    cursor_.set_bounds(w, h);
    cursor_out_.clear();
    cursor_.tick(now_ms, cursor_out_);
    apply_cursor(cursor_out_, now_ms);
    if (cursor_visible_ && now_ms - cursor_moved_ms_ > kCursorIdleMs) hide_cursor();
  }
  void apply_cursor(const std::vector<PadCursor::Output> &outputs, int64_t time_ms) {
    for (const PadCursor::Output &o : outputs) {
      switch (o.kind) {
      case PadCursor::Output::Move:
      case PadCursor::Output::Down:
      case PadCursor::Output::Up: {
        AndroidWindowEvent event{};
        event.type = BIFROST_WINDOW_POINTER;
        event.time_ms = time_ms;
        event.x = o.x; event.y = o.y;
        event.pointer_id = o.finger == 0 ? kMouseFinger : kMouseSecondFinger;
        const bool down = o.kind == PadCursor::Output::Down || (o.kind == PadCursor::Output::Move && o.held);
        event.action = o.kind == PadCursor::Output::Down ? 0 : o.kind == PadCursor::Output::Up ? 1 : (o.held ? 2 : 7);
        event.pressure = down ? 1 : 0;
        pending_.push_back(event);
        cursor_moved_ms_ = time_ms;
        pad_hides_pointer();
        show_cursor(cursor_.x(), cursor_.y());
        break;
      }
      case PadCursor::Output::ReleaseToGame:
        release_game_button(o.button, time_ms);
        break;
      case PadCursor::Output::Benchmark:
        press_benchmark_key(kBenchmarkKey);
        break;
      case PadCursor::Output::Toggled:
        std::fprintf(stderr, "[android-window] controller cursor %s\n", o.on ? "on" : "off");
        if (o.on) {
          // The game must not be left holding what the cursor now owns: A, X and the left stick and triggers.
          release_game_button(padbtn::kSouth, time_ms);
          release_game_button(padbtn::kWest, time_ms);
          center_game_axes(time_ms);
          cursor_moved_ms_ = time_ms;
          pad_hides_pointer();
          show_cursor(cursor_.x(), cursor_.y());
        } else {
          hide_cursor();
        }
        break;
      }
    }
  }
  void show_cursor(float x, float y) {
    const int32_t w = cursor_.width() > 0 ? cursor_.width() : (fixed_w_ ? fixed_w_ : width_);
    const int32_t h = cursor_.height() > 0 ? cursor_.height() : (fixed_h_ ? fixed_h_ : height_);
    const int size = std::clamp(std::min(w, h) / 22, 24, 64);  // app pixels: about as tall as an arrow on a phone
    if (size != cursor_icon_size_) { cursor_icon_ = pad_cursor_bitmap(size); cursor_icon_size_ = size; cursor_icon_x_ = -1; }
    const int ix = int(x), iy = int(y);
    if (cursor_visible_ && ix == cursor_icon_x_ && iy == cursor_icon_y_) return;
    // The picture's top left is the pointer, so near the right or bottom edge the layer would hang outside the panel and the
    // compositor would draw it outside the window: show only the part that fits.
    const int visible_w = std::min(size, w - ix), visible_h = std::min(size, h - iy);
    if (visible_w <= 0 || visible_h <= 0) return;
    const std::vector<uint32_t> cropped = visible_w < size || visible_h < size
        ? pad_cursor_crop(cursor_icon_, size, visible_w, visible_h) : std::vector<uint32_t>();
    const uint32_t *pixels = cropped.empty() ? cursor_icon_.data() : cropped.data();
    if (show_popup(kCursorLayer, ix, iy, visible_w, visible_h, pixels) == 0) {
      cursor_visible_ = true; cursor_icon_x_ = ix; cursor_icon_y_ = iy;
    }
  }
  void hide_cursor() {
    if (!cursor_visible_) return;
    remove_popup(kCursorLayer);
    cursor_visible_ = false; cursor_icon_x_ = cursor_icon_y_ = -1;
  }
  // Tell every pad's game that `button` is up, if it saw it go down.
  void release_game_button(int button, int64_t time_ms) {
    const int key = android_gamepad_key(button);
    for (Pad &pad : pads_) {
      const uint32_t bit = 1u << button;
      if (!key || !(pad.held & bit)) continue;
      pad.held &= ~bit;
      AndroidWindowGamepad payload{};
      payload.kind = BIFROST_GAMEPAD_BUTTON; payload.device = pad.device; payload.key_code = key; payload.action = 1;
      queue_gamepad(payload, time_ms);
    }
  }
  void center_game_axes(int64_t time_ms) {
    static const int kSlots[] = {BIFROST_GAMEPAD_AXIS_X, BIFROST_GAMEPAD_AXIS_Y, BIFROST_GAMEPAD_AXIS_LTRIGGER,
                                 BIFROST_GAMEPAD_AXIS_RTRIGGER};
    for (Pad &pad : pads_) {
      bool changed = false;
      for (int slot : kSlots) if (pad.axes[slot] != 0.0f) { pad.axes[slot] = 0.0f; changed = true; }
      if (!changed) continue;
      AndroidWindowGamepad payload{};
      payload.kind = BIFROST_GAMEPAD_AXES; payload.device = pad.device;
      std::copy(std::begin(pad.axes), std::end(pad.axes), payload.axes);
      queue_gamepad(payload, time_ms);
    }
  }
  void queue_gamepad(const AndroidWindowGamepad &payload, int64_t time_ms) {
    gamepad_.push_back(payload);
    AndroidWindowEvent event{};
    event.type = BIFROST_WINDOW_GAMEPAD;
    event.time_ms = time_ms;
    pending_.push_back(event);
  }
  // Trackpad pinch and middle-button drag as two-finger touch gestures (WheelGestures), and the mouse wheel as a scroll, a
  // two-finger zoom or a one-finger drag (wheel_now), queued in pending_. True when the event was used up here; a button press only lifts the fingers and goes on.
  bool gesture_event(const SDL_Event &e, SDL_WindowID id, int64_t time_ms) {
    const uint64_t now = static_cast<uint64_t>(time_ms);
    gesture_out_.clear();
    auto queue_and_return = [&](bool used) {
      pending_.insert(pending_.end(), gesture_out_.begin(), gesture_out_.end());
      return used;
    };
    auto view = [&](float x, float y, float &ax, float &ay, bool require_inside = false) {
      int pixel_w = 0, pixel_h = 0;
      if (!app_point(x, y, ax, ay, pixel_w, pixel_h)) return false;
      const int app_w = fixed_w_ ? fixed_w_ : pixel_w, app_h = fixed_w_ ? fixed_h_ : pixel_h;
      if (require_inside && !(ax >= 0 && ay >= 0 && ax < app_w && ay < app_h)) return false;
      gestures_.set_view(app_w, app_h);
      return true;
    };
    float ax = 0, ay = 0;
    switch (e.type) {
    case SDL_EVENT_WINDOW_FOCUS_LOST:
      if (e.window.windowID == id) gestures_.cancel(now, gesture_out_);
      return queue_and_return(false);
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
      if (e.button.windowID != id || e.button.which == SDL_TOUCH_MOUSEID) return false;
      if (e.button.button == SDL_BUTTON_MIDDLE) {
        if (mouse_fingers_ || !view(e.button.x, e.button.y, ax, ay)) return true;
        gestures_.drag_begin(ax, ay, now, gesture_out_);
        return queue_and_return(true);
      }
      if (e.button.button == SDL_BUTTON_LEFT || e.button.button == SDL_BUTTON_RIGHT)
        gestures_.cancel(now, gesture_out_);
      return queue_and_return(false);
    case SDL_EVENT_MOUSE_BUTTON_UP:
      if (e.button.windowID != id || e.button.which == SDL_TOUCH_MOUSEID ||
          e.button.button != SDL_BUTTON_MIDDLE) return false;
      gestures_.drag_end(now, gesture_out_);
      return queue_and_return(true);
    case SDL_EVENT_MOUSE_MOTION:
      if (e.motion.windowID != id || e.motion.which == SDL_TOUCH_MOUSEID) return false;
      if (view(e.motion.x, e.motion.y, ax, ay)) { cursor_x_ = ax; cursor_y_ = ay; }
      // A hand on the wheel also moves the mouse a little: the dragging finger stays where it is, and the app hears of neither.
      if (gestures_.swiping()) return true;
      if (!gestures_.dragging()) return false;
      if (!(e.motion.state & SDL_BUTTON_MMASK)) gestures_.drag_end(now, gesture_out_);  // released elsewhere
      else gestures_.drag_move(cursor_x_, cursor_y_, now, gesture_out_);
      return queue_and_return(true);
    case SDL_EVENT_MOUSE_WHEEL: {
      // A wheel step over a letterbox bar must not be clamped onto the panel. Ignore it rather than touching
      // the active pair's positions or idle deadline; those fingers still lift normally.
      if (e.wheel.windowID != id || e.wheel.which == SDL_TOUCH_MOUSEID || mouse_fingers_ ||
          !view(e.wheel.mouse_x, e.wheel.mouse_y, ax, ay, /*require_inside=*/true)) return true;
      cursor_x_ = ax; cursor_y_ = ay;
      const float flip = e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -1.0f : 1.0f;  // up is positive
      const float dx = e.wheel.x * flip, dy = e.wheel.y * flip;
      const SDL_Keymod keys = sdl_.GetModState();
      const bool shift = (keys & SDL_KMOD_SHIFT) != 0;
      const Wheel wheel = wheel_now(keys & SDL_KMOD_CTRL);
      if (wheel != Wheel::Zoom) {
        // With Shift a notch down goes to the right.
        const float across = shift && dx == 0 ? -dy : dx, along = shift && dx == 0 ? 0 : dy;
        if (across == 0 && along == 0) return true;
        if (wheel == Wheel::Drag) {
          gestures_.swipe(across, along, ax, ay, now, gesture_out_);
          return queue_and_return(true);
        }
        gestures_.cancel(now, gesture_out_);  // no finger is down during a scroll, so it can't become a tap
        AndroidWindowEvent scroll{};
        scroll.type = BIFROST_WINDOW_SCROLL;
        scroll.time_ms = time_ms;
        scroll.x = ax; scroll.y = ay;
        scroll.scroll_x = across; scroll.scroll_y = along;
        gesture_out_.push_back(scroll);
        return queue_and_return(true);
      }
      if (shift || std::fabs(dx) > std::fabs(dy)) {
        const float step = gestures_.scroll_step();
        gestures_.pan(-dx * step, dy * step, ax, ay, now, gesture_out_);
      } else if (dy != 0) {
        gestures_.zoom(std::pow(1.12, dy), ax, ay, now, gesture_out_);
      }
      return queue_and_return(true);
    }
#if SDL_VERSION_ATLEAST(3, 4, 0)
    case SDL_EVENT_PINCH_UPDATE:
      if (e.pinch.windowID != id || mouse_fingers_) return true;
      gestures_.zoom(e.pinch.scale, cursor_x_, cursor_y_, now, gesture_out_);
      return queue_and_return(true);
    case SDL_EVENT_PINCH_END:
      gestures_.cancel(now, gesture_out_);
      return queue_and_return(true);
    case SDL_EVENT_PINCH_BEGIN:
      return true;
#endif
    default:
      return false;
    }
  }
  int fail(const char *operation) {
    std::fprintf(stderr, "[android] SDL3 %s failed: %s\n", operation, sdl_.GetError());
    return -EIO;
  }
  // Read the window's pixel size and refresh the ratio its layers scale by.
  // A compositor keeps a new window inside the desktop's work area, clamping one dimension and changing the shape
  // the app was opened for: a 720x1280 phone window became 720x692, and a fixed-size app kept that near-square
  // window for good (Roblox, Subway Surfers). The clamp also tells us the work area's limit in that dimension
  // (`area_*_`, desktop units; later resizes by the app are honored beyond it). Ask again for the largest window
  // of the requested shape that fits. A compositor that scaled both dimensions alike, or ignores the request,
  // leaves it as it is. True when the window was resized (the caller refreshes the pixel size).
  bool fit_new_window(int32_t width, int32_t height) {
    sdl_.SyncWindow(window_);
    int logical_w = 0, logical_h = 0;
    if (!sdl_.GetWindowSize(window_, &logical_w, &logical_h) || logical_w <= 0 || logical_h <= 0 ||
        (logical_w >= width && logical_h >= height))
      return false;
    if (logical_w < width) area_w_ = logical_w;
    if (logical_h < height) area_h_ = logical_h;
    const double fit = std::min(double(logical_w) / width, double(logical_h) / height);
    const int fit_w = std::max(1, int(std::lround(width * fit))), fit_h = std::max(1, int(std::lround(height * fit)));
    if ((fit_w == logical_w && fit_h == logical_h) || !sdl_.SetWindowSize(window_, fit_w, fit_h)) return false;
    sdl_.SyncWindow(window_);
    return true;
  }
  // A window created maximised: its size is the work area, which the app's display takes as it is. False when the
  // compositor did not maximise it (a tiling desktop), and it then opens like any other.
  bool opened_maximized() {
    sdl_.SyncWindow(window_);
    int logical_w = 0, logical_h = 0;
    if (!(sdl_.GetWindowFlags(window_) & SDL_WINDOW_MAXIMIZED) || !sdl_.GetWindowSize(window_, &logical_w, &logical_h) ||
        logical_w <= logical_h || !update_ratio(width_, height_))
      return false;
    area_w_ = logical_w; area_h_ = logical_h;
    return true;
  }
  void toggle_fullscreen() {
    const bool on = !(sdl_.GetWindowFlags(window_) & SDL_WINDOW_FULLSCREEN);
    // The compositor answers with the new size, which reaches the app like any resize; leaving fullscreen brings the
    // windowed size back.
    if (!sdl_.SetWindowFullscreen(window_, on)) fail("fullscreen");
  }
  // Give the window the size it had when it last closed, or maximise it when it was and could not open that way. The app
  // has already fixed its shape by now: a fixed-size app's panel (fit into any window), an orientation (a window of that
  // shape). So this is an ordinary resize, as if the user had dragged the window, never a different size to open at.
  void restore_size() {
    if (!size_pending_) return;
    size_pending_ = false;
    int32_t w = saved_w_, h = saved_h_;
    SDL_Rect bounds{};
    const SDL_DisplayID display = sdl_.GetDisplayForWindow(window_);
    sdl_.SyncWindow(window_);
    int current_w = 0, current_h = 0;
    if (!sdl_.GetWindowSize(window_, &current_w, &current_h) || current_w <= 0 || current_h <= 0 ||
        (sdl_.GetWindowFlags(window_) & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MAXIMIZED)))
      return;
    if (saved_maximized_) {
      if (!sdl_.MaximizeWindow(window_)) fail("remembered window state");
      return;
    }
    if (display && sdl_.GetDisplayBounds(display, &bounds)) remembered_size::fit(w, h, bounds.w, bounds.h);
    remembered_size::fit(w, h, area_w_, area_h_);  // the work area the first window was clamped to, once learned
    // An app that asked for an orientation keeps that shape: the remembered size is the room it may take.
    if (orientation_axis_ && !fixed_w_) {
      w = current_w; h = current_h;
      remembered_size::fit_shape(w, h, std::min(saved_w_, bounds.w > 0 ? bounds.w : saved_w_),
                                 std::min(saved_h_, bounds.h > 0 ? bounds.h : saved_h_));
    }
    if ((w != current_w || h != current_h) && !sdl_.SetWindowSize(window_, w, h)) fail("remembered window size");
  }
  // Remember the window's size, and whether it is maximised, for the next launch. A maximised window has no size of its own
  // to keep, so the earlier one stays; a fullscreen, minimised or hidden one leaves everything as it was.
  void save_size() {
    if (size_path_.empty()) return;
    const SDL_WindowFlags flags = sdl_.GetWindowFlags(window_);
    if (flags & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN)) return;
    int w = saved_w_, h = saved_h_;
    const bool maximized = flags & SDL_WINDOW_MAXIMIZED;
    if (!maximized && !sdl_.GetWindowSize(window_, &w, &h)) return;
    if (remembered_size::store(size_path_, w, h, maximized)) { saved_w_ = w; saved_h_ = h; }
  }
  bool update_ratio(int32_t &pixel_w, int32_t &pixel_h) {
    int logical_w = 0, logical_h = 0;
    pixel_w = pixel_h = 0;
    if (!sdl_.GetWindowSizeInPixels(window_, &pixel_w, &pixel_h) ||
        !sdl_.GetWindowSize(window_, &logical_w, &logical_h) ||
        pixel_w <= 0 || pixel_h <= 0 || logical_w <= 0 || logical_h <= 0)
      return false;
    std::lock_guard lock(g_layer_geometry_mu);
    const double density = double(pixel_w) / logical_w;
    const bool changed = ratio_->exchange(density) != density;
    bool refit = changed && width_ == pixel_w && height_ == pixel_h;
    if (fixed_w_) {
      // Uniform scale into the window, centered when the compositor ignores the aspect hint.
      const double fit = std::min(double(pixel_w) / fixed_w_, double(pixel_h) / fixed_h_);
      const double x = (pixel_w - fixed_w_ * fit) / 2, y = (pixel_h - fixed_h_ * fit) / 2;
      refit = changed || g_fit.scale.load() != fit || g_fit.x.load() != x || g_fit.y.load() != y;
      g_fit.scale.store(fit);
      g_fit.x.store(x);
      g_fit.y.store(y);
    }
    if (refit) for (WaylandPixels *layer : g_layers) layer->refit_locked(ratio_);
    if (x11_) x11_->fit(g_fit.scale.load(), g_fit.x.load(), g_fit.y.load(), pixel_w, pixel_h);
    return true;
  }
  void clear_binding() noexcept {
    if (wl_window_) wl_fns_->destroy(wl_window_);
    wl_window_ = nullptr;
    wl_fns_.reset();
    if (x11_content_) x11_->remove(x11_content_);
    x11_content_ = 0;
    binding_ = {};
  }
  // SDL's offscreen driver (SDL_VIDEODRIVER=offscreen): a window that nobody sees.
  bool unseen() { return std::strcmp(sdl_.GetCurrentVideoDriver(), "offscreen") == 0; }
  // The layers of a window on X11, made with the first one; false on Wayland and where X lacks what they need.
  bool x11_layers() {
    if (x11_) return true;
    const auto props = sdl_.GetWindowProperties(window_);
    auto display = static_cast<_XDisplay *>(sdl_.GetPointerProperty(props, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr));
    const auto window = sdl_.GetNumberProperty(props, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0);
    int pixel_w = 0, pixel_h = 0;
    if (!display || !window || !sdl_.GetWindowSizeInPixels(window_, &pixel_w, &pixel_h)) return false;
    auto layers = X11Layers::create(display, static_cast<unsigned long>(window));
    if (!layers) return false;
    layers->fit(g_fit.scale.load(), g_fit.x.load(), g_fit.y.load(), pixel_w, pixel_h);
    std::lock_guard lock(g_layer_geometry_mu);  // update_ratio and watch_x11 read it
    x11_ = std::move(layers);
    return true;
  }
  // SDL calls it for each X event it reads, before it handles the event.
  static bool SDLCALL watch_x11(void *data, XEvent *event) {
    auto &self = *static_cast<SdlAndroidWindowBackend *>(data);
    std::shared_ptr<X11Layers> layers;
    {
      std::lock_guard lock(g_layer_geometry_mu);
      layers = self.x11_;
    }
    if (layers) layers->host_event(*event);
    return true;
  }
  // The window's bounds are its own surface: declare them (xdg_surface.set_window_geometry). SDL does not on a compositor
  // with wp_viewporter, and undeclared they are that surface plus every subsurface (xdg-shell), so a video or popup layer
  // reaching past the window grows or moves it: KWin pushed a maximised window down. Only on the xdg_surface SDL made,
  // which carries its wl_surface's user data (SDL_waylandwindow.c); libdecor's, round its title bar, declares its own.
  void declare_window_geometry() {
    const auto props = sdl_.GetWindowProperties(window_);
    auto proxy = [&](const char *name) { return static_cast<wl_proxy *>(sdl_.GetPointerProperty(props, name, nullptr)); };
    wl_proxy *xdg = proxy(SDL_PROP_WINDOW_WAYLAND_XDG_SURFACE_POINTER);
    // Without its toplevel role the request is a protocol error.
    if (!xdg || !proxy(SDL_PROP_WINDOW_WAYLAND_XDG_TOPLEVEL_POINTER)) return;
    wl_proxy *surface = proxy(SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER);
    int w = 0, h = 0;
    if (!surface || wl_proxy_get_user_data(xdg) != wl_proxy_get_user_data(surface) ||
        !sdl_.GetWindowSize(window_, &w, &h) || w <= 0 || h <= 0)
      return;
    constexpr uint32_t kSetWindowGeometry = 3;  // ThirdParty/WaylandXML/xdg-shell.xml, xdg_surface
    wl_proxy_marshal_flags(xdg, kSetWindowGeometry, nullptr, wl_proxy_get_version(xdg), 0, 0, 0, w, h);
  }
  // SDL sends a new size from inside its configure handler, before it acknowledges it: declared here, the bounds are
  // part of the same commit. Declaring them again on any other window event covers a window shown anew.
  static bool SDLCALL watch_window(void *data, SDL_Event *event) {
    auto &self = *static_cast<SdlAndroidWindowBackend *>(data);
    if (self.window_ && event->type >= SDL_EVENT_WINDOW_FIRST && event->type <= SDL_EVENT_WINDOW_LAST &&
        event->window.windowID == self.sdl_.GetWindowID(self.window_))
      self.declare_window_geometry();
    return true;
  }
  // Managed SurfaceView layers are subsurfaces; nothing else draws into the
  // SDL window's own surface then (its wl_egl_window may exist but stays
  // unused), and Wayland maps the window only once that surface has a buffer.
  // SDL acknowledges a new window state (maximised, tiled, on another display) and leaves the commit that applies it to the
  // window's next frame; during an interactive resize even the acknowledgement waits for a frame callback. The app draws in
  // child surfaces, so nothing else commits the window's own one, and without this a change that keeps its pixel size is
  // never applied: the window stays as it was. SDL reports every such change as a window event.
  void commit_window_state() {
    if (!backdrop_.active()) return;
    refresh_backdrop();
    backdrop_.commit();
  }
  void refresh_backdrop() {
    auto props = sdl_.GetWindowProperties(window_);
    auto display = static_cast<wl_display*>(sdl_.GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr));
    auto surface = static_cast<wl_surface*>(sdl_.GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr));
    int pixel_w = 0, pixel_h = 0;
    if (display && surface && sdl_.GetWindowSizeInPixels(window_, &pixel_w, &pixel_h))
      backdrop_.show(display, surface, pixel_w, pixel_h, start_picture_.get());
  }
  // On Wayland it is the backdrop's picture, on X11 a layer below all others.
  void show_start_picture() {
    const auto props = sdl_.GetWindowProperties(window_);
    if (sdl_.GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr)) { refresh_backdrop(); return; }
    int w = 0, h = 0;
    if (!x11_layers() || !sdl_.GetWindowSizeInPixels(window_, &w, &h) || w <= 0 || h <= 0) return;
    if (start_layer_ && w == start_w_ && h == start_h_) return;
    if (!start_layer_) start_layer_ = x11_->add_bottom();
    std::vector<uint32_t> pixels(size_t(w) * size_t(h));
    start_picture_->paint(pixels.data(), w, h);
    x11_->place(start_layer_, 0, 0, w, h, w, h);
    x11_->put(start_layer_, PixelBox::of(0, 0, w, h), pixels.data());
    start_w_ = w; start_h_ = h;
  }
  // Back to black, which the bands beside a fixed panel and a picture with holes show. An app made of Android views alone is never
  // seen to draw: its windows cover the picture, and the bands follow a while after its first one.
  void follow_start_picture() {
    if (!start_picture_) return;
    constexpr int64_t kViewsOnlyMs = 20000;
    const bool drew = g_app_drew.load(std::memory_order_relaxed);
    if (!drew && !(start_layers_ms_ && monotonic_ms() - start_layers_ms_ > kViewsOnlyMs)) {
      if (start_layer_) show_start_picture();  // the window's size may be new
      return;
    }
    start_picture_.reset();
    if (start_layer_) { x11_->remove(start_layer_); start_layer_ = 0; }
    if (!backdrop_.active()) return;
    if (start_layers_ms_) refresh_backdrop();
    else backdrop_.reset();  // the app draws into the window's own surface
  }
  // Host pointer keys: the two mouse fingers, then touchscreen fingers.
  // AndroidSurfaceManager assigns the Android pointer ids.
  static constexpr int32_t kMouseFinger = 0, kMouseSecondFinger = 1, kFirstTouchFinger = 2;
  uint32_t mouse_fingers_ = 0; // bit per mouse finger reported down
  unsigned traced_moves_ = 0;  // trace_pointer: moves since the last press,
  int64_t traced_move_ms_ = 0;  // and when one was last shown
  bool visible_ = true;        // the last BIFROST_WINDOW_VISIBILITY state reported
  bool overlay_key_ = false;  // F10 since the last take_overlay_key
  BenchmarkKey benchmark_key_ = kNoBenchmarkKey;  // F9, or Select and the right stick, since the last take_benchmark_key
  void press_benchmark_key(BenchmarkKey key) { benchmark_key_ = benchmark_key_ ? kNoBenchmarkKey : key; }  // twice is not at all
  bool dark_ = false;          // the colour scheme last reported (BIFROST_WINDOW_THEME), or at open
  bool clipboard_stale_ = false;  // the desktop clipboard may have changed since poll_clipboard last read it
  static constexpr const char *kClipboardImage = "image/png";
  bool clipboard_image_ = false;  // poll_clipboard found another program's picture; clipboard_image_offered tells it once
  bool clipboard_own_ = false;    // the clipboard still holds the picture set_clipboard_image put there
  // What the mouse wheel does (BIFROST_ANDROID_WHEEL). Auto scrolls where the app asked for it (set_wheel_scrolls: one that is no game)
  // and zooms elsewhere. Ctrl does the other one.
  enum class Wheel { Auto, Scroll, Zoom, Drag };
  Wheel wheel_ = Wheel::Auto;
  bool wheel_scrolls_ = false;
  Wheel wheel_now(bool other) const {
    const Wheel wheel = wheel_ == Wheel::Auto ? wheel_scrolls_ ? Wheel::Scroll : Wheel::Zoom : wheel_;
    return !other ? wheel : wheel == Wheel::Zoom ? Wheel::Scroll : Wheel::Zoom;
  }
  // Wheel, pinch and middle-drag gestures: their synthetic fingers wait in pending_ for the next polls.
  WheelGestures gestures_;
  std::deque<AndroidWindowEvent> pending_;
  std::vector<WheelEvent> gesture_out_;
  // Open gamepads, keyed by SDL's instance id (never reused while SDL runs), with the axis state an AXES
  // payload carries and the held buttons (bit per SDL_GamepadButton) a focus loss releases.
  struct Pad { SDL_Gamepad *handle; SDL_JoystickID device; float axes[BIFROST_GAMEPAD_AXIS_COUNT]; uint32_t held; bool rumbles; };
  bool gamepads_ready_ = false;
  bool pad_hid_cursor_ = false;  // the pointer is hidden because a pad is in use
  // rumble_gamepad comes from another thread: the window's thread holds this to change the list or focused_, and that one to
  // read them and use a handle. SDL's joystick lock is taken inside it, never around it.
  std::mutex pads_mu_;
  std::vector<Pad> pads_;
  bool focused_ = false;  // the window had keyboard focus at the last poll
  std::deque<AndroidWindowGamepad> gamepad_;
  float cursor_x_ = 0, cursor_y_ = 0;  // last cursor position in app pixels
  // Desktop text input (set_text_input). Payloads wait here for poll_text;
  // text_reports_ counts TEXT events still owed beyond the one just returned.
  bool text_active_ = false;
  std::deque<AndroidWindowText> text_;
  unsigned text_reports_ = 0;
  // Keys whose press became text: their release is dropped with them.
  std::vector<SDL_Scancode> text_keys_;
  // BIFROST_TEXT_SCRIPT (tests): events pushed into SDL's own queue once text
  // input starts, so they take the real path through poll(). A step is its
  // items pushed together (a key and the text it produced stay adjacent).
  struct ScriptItem { int op; SDL_Scancode scancode; std::string text; };  // 0 down, 1 up, 2 text, 3 edit
  std::vector<std::vector<ScriptItem>> script_;
  size_t script_next_ = 0;
  int64_t script_due_ms_ = 0;
  static int64_t monotonic_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
  }
  void load_script() {
    script_.clear();
    script_next_ = 0;
    script_due_ms_ = monotonic_ms() + 100;
    const std::string &source = sys_dbg().text_script;
    for (size_t at = 0; !source.empty() && at <= source.size();) {
      size_t end = source.find(';', at);
      if (end == std::string::npos) end = source.size();
      const std::string text = source.substr(at, end - at);
      std::vector<ScriptItem> step;
      for (size_t item_at = 0; item_at <= text.size();) {
        size_t item_end = text.find(',', item_at);
        if (item_end == std::string::npos) item_end = text.size();
        const std::string item = text.substr(item_at, item_end - item_at);
        const size_t colon = item.find(':');
        if (colon != std::string::npos) {
          const std::string op = item.substr(0, colon), arg = item.substr(colon + 1);
          if (op == "down" || op == "up") {
            const SDL_Scancode code = sdl_.GetScancodeFromName(arg.c_str());
            if (code != SDL_SCANCODE_UNKNOWN) step.push_back({op == "down" ? 0 : 1, code, {}});
          } else if (op == "text") {
            step.push_back({2, SDL_SCANCODE_UNKNOWN, arg});
          } else if (op == "edit") {
            step.push_back({3, SDL_SCANCODE_UNKNOWN, arg});
          }
        }
        item_at = item_end + 1;
      }
      if (!step.empty()) script_.push_back(std::move(step));
      at = end + 1;
    }
  }
  void run_script() {
    if (!text_active_ || script_next_ >= script_.size() || monotonic_ms() < script_due_ms_) return;
    const SDL_WindowID id = sdl_.GetWindowID(window_);
    for (const ScriptItem &item : script_[script_next_]) {
      SDL_Event e{};
      if (item.op <= 1) {
        e.type = item.op == 0 ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
        e.key.windowID = id;
        e.key.scancode = item.scancode;
        e.key.key = sdl_.GetKeyFromScancode(item.scancode, SDL_KMOD_NONE, false);
        e.key.down = item.op == 0;
      } else if (item.op == 2) {
        e.type = SDL_EVENT_TEXT_INPUT;
        e.text.windowID = id;
        e.text.text = item.text.c_str();
      } else {
        e.type = SDL_EVENT_TEXT_EDITING;
        e.edit.windowID = id;
        e.edit.text = item.text.c_str();
      }
      e.common.timestamp = sdl_.GetTicksNS();
      sdl_.PushEvent(&e);
    }
    ++script_next_;
    script_due_ms_ = monotonic_ms() + 100;
  }
  // Queues `s` as payloads of at most BIFROST_WINDOW_TEXT_MAX bytes, cut between
  // characters; a composition keeps only its first payload. Returns the count.
  unsigned queue_text(uint32_t kind, const char *s) {
    const size_t total = s ? std::strlen(s) : 0;
    size_t at = 0;
    unsigned count = 0;
    do {
      if (text_.size() >= 256) break;  // the guest is not draining: bound the queue
      size_t n = std::min<size_t>(total - at, BIFROST_WINDOW_TEXT_MAX);
      while (n > 0 && at + n < total && (static_cast<unsigned char>(s[at + n]) & 0xC0) == 0x80) --n;
      if (n == 0 && total > at) break;  // no valid character fits a payload
      AndroidWindowText text{};
      text.kind = kind;
      text.length = static_cast<uint32_t>(n);
      if (n) std::memcpy(text.utf8, s + at, n);
      text_.push_back(text);
      ++count;
      at += n;
    } while (at < total && kind == BIFROST_WINDOW_TEXT_COMMIT);
    return count;
  }
  // While the desktop's text input is active, a key press that produced text
  // reaches the editor as that text, not also as a key event (each character
  // would type twice). SDL queues the text right behind its key, so a press
  // followed by text is consumed with its release. Shortcuts and non-printing
  // keys produce no text and stay key events.
  bool key_became_text(const SDL_Event &e) {
    auto held = std::find(text_keys_.begin(), text_keys_.end(), e.key.scancode);
    if (e.type == SDL_EVENT_KEY_UP) {
      if (held == text_keys_.end()) return false;
      text_keys_.erase(held);
      return true;
    }
    if (!text_active_) return false;
    SDL_Event next;
    if (sdl_.PeepEvents(&next, 1, SDL_PEEKEVENT, SDL_EVENT_FIRST, SDL_EVENT_LAST) != 1 ||
        (next.type != SDL_EVENT_TEXT_INPUT && next.type != SDL_EVENT_TEXT_EDITING))
      return false;
    if (held == text_keys_.end()) {
      if (text_keys_.size() >= 32) text_keys_.erase(text_keys_.begin());
      text_keys_.push_back(e.key.scancode);
    }
    return true;
  }
  Sdl3 sdl_;
  SDL_Window *window_ = nullptr;
  SDL_Cursor *cursors_[BIFROST_WINDOW_CURSOR_COUNT] = {};  // created on first use, by set_cursor
  bool cursor_hidden_ = false;
  std::unique_ptr<WlEglFns> wl_fns_;
  void *wl_window_ = nullptr;
  AndroidWindowBinding binding_;
  std::map<uint32_t, std::unique_ptr<PixelLayer>> popups_;
  WaylandBackdrop backdrop_;
  std::unique_ptr<StartPicture> start_picture_;  // until the app has drawn
  X11Layers::Id start_layer_ = 0;
  int32_t start_w_ = 0, start_h_ = 0;
  int64_t start_layers_ms_ = 0;  // when the app made its first layer
  std::shared_ptr<X11Layers> x11_;    // x11_layers()
  X11Layers::Id x11_content_ = 0;     // the main window's own content, once binding() asked for it
  PixelRatio ratio_ = std::make_shared<std::atomic<double>>(1.0);
  int32_t fixed_w_ = 0, fixed_h_ = 0;  // set_fixed_size
  int32_t resolution_ = 0;  // BIFROST_ANDROID_RESOLUTION: the fixed panel's short side in pixels, 0 follows the window
  int32_t panel_long_ = 0, panel_short_ = 0;  // open()'s size in desktop units
  int32_t open_panel_w_ = 0, open_panel_h_ = 0;  // the panel set_fixed_size gave, before the Resolution setting
  int32_t area_w_ = INT32_MAX, area_h_ = INT32_MAX;  // work area limits learned from the open clamp or maximised size
  int32_t orientation_axis_ = 0;
  bool oriented_ = false;             // the app has asked for an orientation since open()
  bool reshape_on_rotation_ = false;  // BIFROST_ANDROID_ROTATION=reshape
  bool run_in_background_ = false;    // BIFROST_ANDROID_RUN_IN_BACKGROUND=1
  std::string size_path_;                 // BIFROST_ANDROID_WINDOW_STATE: where this app's window size is kept
  int32_t saved_w_ = 0, saved_h_ = 0;     // the size read from it at open (open()'s own without one), desktop units
  bool saved_maximized_ = false;          // and whether the window was maximised
  bool size_pending_ = false;             // not applied yet
  int32_t width_ = 800, height_ = 600;
  int64_t last_pump_log_ms_ = 0;
  // The gamepad's pointer for touch-only apps (PadCursor), its picture in a popup layer, and what it queued this poll.
  static constexpr uint32_t kCursorLayer = 0xFFFFFF01u;
  static constexpr int64_t kCursorIdleMs = 4000;  // the picture goes away when the pointer has not moved this long
  PadCursor cursor_{current_pad_cursor_mode()};
  std::vector<PadCursor::Output> cursor_out_;
  std::vector<uint32_t> cursor_icon_;
  int cursor_icon_size_ = 0, cursor_icon_x_ = -1, cursor_icon_y_ = -1;
  bool cursor_visible_ = false;
  int64_t cursor_moved_ms_ = 0;
#endif
};
} // namespace
std::unique_ptr<AndroidWindowBackend> make_sdl_android_window_backend() {
  return std::make_unique<SdlAndroidWindowBackend>();
}
void set_pad_cursor_mode(int mode) { g_pad_cursor_mode.store(mode); }
int pad_cursor_mode_for_name(const std::string &name) {
  if (name == "auto") return 0;
  if (name == "gamepad") return 1;
  if (name == "cursor") return 2;
  return -1;
}
} // namespace frost
