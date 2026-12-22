#include "System/Android/Window/OffscreenWindow.hpp"
#if defined(BIFROST_USE_SDL3)
#include "System/Android/Window/WaylandEgl.hpp"
#include <X11/Xlib.h>
#include <cerrno>
#include <cstring>
#include <mutex>
#include <unistd.h>
#include <wayland-client.h>
#endif
namespace frost {
#if defined(BIFROST_USE_SDL3)
namespace {
class OffscreenWaylandWindow final : public AndroidWindowBackend {
public:
  OffscreenWaylandWindow(wl_display *display, int32_t width, int32_t height) : display_(display) {
    // Its own queue: the connection may be SDL's, whose events are not ours to dispatch.
    queue_ = wl_display_create_queue(display_);
    if (!queue_ || !egl_.create) return;
    auto wrapper = static_cast<wl_display *>(wl_proxy_create_wrapper(display_));
    if (!wrapper) return;
    wl_proxy_set_queue(reinterpret_cast<wl_proxy *>(wrapper), queue_);
    registry_ = wl_display_get_registry(wrapper);
    wl_proxy_wrapper_destroy(wrapper);
    static const wl_registry_listener listener = {
      [](void *data, wl_registry *registry, uint32_t id, const char *name, uint32_t) {
        auto &self = *static_cast<OffscreenWaylandWindow *>(data);
        if (!self.compositor_ && !std::strcmp(name, "wl_compositor"))
          self.compositor_ = static_cast<wl_compositor *>(wl_registry_bind(registry, id, &wl_compositor_interface, 1));
      }, [](void *, wl_registry *, uint32_t) {}};
    wl_registry_add_listener(registry_, &listener, this);
    if (wl_display_roundtrip_queue(display_, queue_) < 0 || !compositor_) return;
    surface_ = wl_compositor_create_surface(compositor_);
    if (surface_) window_ = egl_.create(surface_, width, height);
  }
  ~OffscreenWaylandWindow() override { close(); }
  const char *name() const noexcept override { return "wayland-offscreen"; }
  int open(const char *, int32_t, int32_t) override { return window_ ? 0 : -ENODEV; }
  // Everything on the connection goes here: the window that owns it can close before this object is destroyed.
  void close() noexcept override {
    if (window_) egl_.destroy(window_);
    if (surface_) wl_surface_destroy(surface_);
    if (compositor_) wl_compositor_destroy(compositor_);
    if (registry_) wl_registry_destroy(registry_);
    if (queue_) { wl_display_flush(display_); wl_event_queue_destroy(queue_); }
    window_ = nullptr; surface_ = nullptr; compositor_ = nullptr; registry_ = nullptr; queue_ = nullptr;
  }
  int resize(int32_t width, int32_t height, bool) override {
    if (!window_ || width <= 0 || height <= 0) return -EINVAL;
    egl_.resize(window_, width, height, 0, 0);
    return 0;
  }
  AndroidWindowBinding binding() override { return {reinterpret_cast<uint64_t>(window_), display_}; }
  int poll(AndroidWindowEvent &event) override { event = {}; return 0; }
private:
  wl_display *display_;
  wl_event_queue *queue_ = nullptr;
  wl_registry *registry_ = nullptr;
  wl_compositor *compositor_ = nullptr;
  wl_surface *surface_ = nullptr;
  WlEglFns egl_;
  void *window_ = nullptr;
};
class OffscreenX11Window final : public AndroidWindowBackend {
public:
  OffscreenX11Window(Display *display, int32_t width, int32_t height) : display_(display) {
    window_ = XCreateSimpleWindow(display_, DefaultRootWindow(display_), 0, 0, unsigned(width), unsigned(height), 0, 0, 0);
    XFlush(display_);
  }
  ~OffscreenX11Window() override { close(); }
  const char *name() const noexcept override { return "x11-offscreen"; }
  int open(const char *, int32_t, int32_t) override { return window_ ? 0 : -ENODEV; }
  void close() noexcept override {
    if (window_) { XDestroyWindow(display_, window_); XFlush(display_); }
    window_ = 0;
  }
  int resize(int32_t width, int32_t height, bool) override {
    if (!window_ || width <= 0 || height <= 0) return -EINVAL;
    XResizeWindow(display_, window_, unsigned(width), unsigned(height));
    XSync(display_, False);  // the server has the new size before EGL asks for it
    return 0;
  }
  AndroidWindowBinding binding() override { return {window_, display_}; }
  int poll(AndroidWindowEvent &event) override { event = {}; return 0; }
private:
  Display *display_;
  Window window_ = 0;
};
}
NativeDisplay offscreen_display() {
  static std::mutex mutex;
  static NativeDisplay display;
  static pid_t owner = 0;
  std::lock_guard lock(mutex);
  // The parent's connection is not this process's: its socket carries the parent's requests. Left as it is, not closed.
  if (owner == getpid()) return display;
  owner = getpid(); display = {};
  if (wl_display *wayland = wl_display_connect(nullptr)) display = {NativeDisplay::Kind::Wayland, wayland};
  else if (Display *x11 = (XInitThreads(), XOpenDisplay(nullptr))) display = {NativeDisplay::Kind::X11, x11};
  return display;
}
std::unique_ptr<AndroidWindowBackend> make_offscreen_window(NativeDisplay display, int32_t width, int32_t height) {
  if (!display.handle || width <= 0 || height <= 0) return {};
  std::unique_ptr<AndroidWindowBackend> window;
  if (display.kind == NativeDisplay::Kind::Wayland)
    window = std::make_unique<OffscreenWaylandWindow>(static_cast<wl_display *>(display.handle), width, height);
  else if (display.kind == NativeDisplay::Kind::X11)
    window = std::make_unique<OffscreenX11Window>(static_cast<Display *>(display.handle), width, height);
  return window && window->binding().window ? std::move(window) : nullptr;
}
#else
NativeDisplay offscreen_display() { return {}; }
std::unique_ptr<AndroidWindowBackend> make_offscreen_window(NativeDisplay, int32_t, int32_t) { return {}; }
#endif
}
