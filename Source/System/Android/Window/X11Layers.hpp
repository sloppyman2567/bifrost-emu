#pragma once
// Draws the layers of an Android window on X11. X can neither scale what a window holds nor blend one window over its
// siblings (the Composite extension's automatic update copies a 32-bit child over what is below it), so every layer is
// kept off screen and drawn into the host window here: scaled and centred by the window's fit, in stacking order, with
// alpha. That is what a Wayland compositor does with subsurfaces and viewports.
#include "System/Android/Window/PixelBox.hpp"
#include <chrono>
#include <cstdint>
#include <memory>

struct _XDisplay;
union _XEvent;

namespace frost {
class X11Layers {
public:
  using Id = uintptr_t;  // never 0
  // `host` is a window of the server `display` is connected to; the layers use a connection of their own. Null, with a
  // line on stderr, when the server or its client libraries lack Render, Composite or Damage. The window manager is asked
  // to hold each new window size back until the app has drawn it, for `patience` at most.
  static std::shared_ptr<X11Layers> create(_XDisplay *display, unsigned long host,
                                           std::chrono::milliseconds patience = std::chrono::milliseconds(100));
  ~X11Layers();
  X11Layers(const X11Layers &) = delete;
  X11Layers &operator=(const X11Layers &) = delete;

  // Before the host window is destroyed. Every later call does nothing.
  void close();
  // For a host window of w x h: app pixels are scaled by `scale` and moved by (x, y) host window pixels, which centres them.
  void fit(double scale, double x, double y, int32_t w, int32_t h);
  // Every event the maker of the host window reads from its own connection: X sends the window manager's resize requests
  // to no other client.
  void host_event(const _XEvent &event);

  Id add();         // a layer on top of the others, empty until it gets a window or pixels
  Id add_bottom();  // the host window's own content: below the others and never fitted
  void remove(Id layer);
  void below(Id layer, Id sibling);
  void visible(Id layer, bool shown);
  // The frame in app pixels and the size of the buffer behind it, which is scaled to the frame.
  void place(Id layer, int32_t x, int32_t y, int32_t w, int32_t h, int32_t buffer_w, int32_t buffer_h);
  // The window EGL or Vulkan renders this layer into, made on the first call at the buffer size: one without alpha when
  // `opaque`. 0 when there is none.
  unsigned long window(Id layer, bool opaque);
  // Premultiplied 0xAARRGGBB words, box.width() to a row, for that part of the layer's buffer. A layer without a window
  // keeps them in a pixmap.
  int put(Id layer, const PixelBox &box, const uint32_t *pixels);

private:
  struct State;
  explicit X11Layers(std::unique_ptr<State> state);
  std::unique_ptr<State> state_;
};
}  // namespace frost
