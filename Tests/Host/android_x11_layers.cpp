// The X11 layers against a real X server: where a fitted layer shows, scaling, blending, stacking, and frames another
// connection draws, as EGL's does. Reads back its own small window, which takes no focus. Skips without an X server.
#include "System/Android/Window/X11Layers.hpp"
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>
using frost::PixelBox;
using frost::X11Layers;
namespace {
Display *display;
Window host;
int failures = 0;
uint32_t pixel(int x, int y) {
  XImage *image = XGetImage(display, host, x, y, 1, 1, AllPlanes, ZPixmap);
  if (!image) return 0xffffffff;
  const uint32_t value = uint32_t(XGetPixel(image, 0, 0)) & 0xffffff;
  XDestroyImage(image);
  return value;
}
bool near(uint32_t a, uint32_t b) {
  for (int shift : {0, 8, 16}) if (std::abs(int(a >> shift & 255) - int(b >> shift & 255)) > 1) return false;
  return true;
}
// Frames arrive through the server, so a pixel gets two seconds to become what it should be.
void expect(const char *what, int x, int y, uint32_t want) {
  uint32_t got = 0;
  for (int i = 0; i < 200; ++i) {
    if (near(got = pixel(x, y), want)) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  std::fprintf(stderr, "FAIL %s: (%d, %d) is %06x, not %06x\n", what, x, y, got, want);
  ++failures;
}
// A frame drawn elsewhere and copied into the window, as EGL presents one: Xwayland makes what is filled directly opaque.
void fill(Window window, uint32_t color, int x, int y, int w, int h) {
  XWindowAttributes attributes{};
  XGetWindowAttributes(display, window, &attributes);
  const Pixmap frame = XCreatePixmap(display, window, unsigned(w), unsigned(h), unsigned(attributes.depth));
  GC gc = XCreateGC(display, frame, 0, nullptr);
  XSetForeground(display, gc, color);
  XFillRectangle(display, frame, gc, 0, 0, unsigned(w), unsigned(h));
  XCopyArea(display, frame, window, gc, 0, 0, unsigned(w), unsigned(h), x, y);
  XFreeGC(display, gc);
  XFreePixmap(display, frame);
  XFlush(display);
}
void put(X11Layers &layers, X11Layers::Id id, uint32_t color, int x, int y, int w, int h) {
  std::vector<uint32_t> pixels(size_t(w) * h, color);
  if (layers.put(id, PixelBox::of(x, y, w, h), pixels.data())) { std::fprintf(stderr, "FAIL put\n"); ++failures; }
}
}  // namespace
int main() {
  display = XOpenDisplay(nullptr);
  if (!display) { std::puts("SKIP android_x11_layers: no X server"); return 0; }
  XSetWindowAttributes attributes{};
  attributes.override_redirect = True;
  attributes.background_pixel = 0xff00ff;
  host = XCreateWindow(display, DefaultRootWindow(display), 0, 0, 128, 80, 0, CopyFromParent, InputOutput, CopyFromParent,
                       CWOverrideRedirect | CWBackPixel, &attributes);
  XMapWindow(display, host);
  XSync(display, False);
  auto layers = X11Layers::create(display, host);
  if (!layers) { std::puts("SKIP android_x11_layers: no layers on this X server"); return 0; }

  // A 72x128 phone panel in a 128x80 window: scaled by 0.625 to 45x80 and centred, black beside it.
  const double scale = 80.0 / 128, left = (128 - 72 * scale) / 2;
  layers->fit(scale, left, 0);
  const auto game = layers->add();
  layers->place(game, 0, 0, 72, 128, 72, 128);
  const Window window = layers->window(game, true);
  fill(window, 0x204060, 0, 0, 72, 64);
  fill(window, 0x80c0e0, 0, 64, 72, 64);
  expect("top of the panel", 64, 5, 0x204060);
  expect("panel's left edge", 43, 5, 0x204060);
  expect("panel's right edge", 84, 5, 0x204060);
  expect("bottom of the panel, scaled into the window", 64, 75, 0x80c0e0);
  expect("left bar", 5, 40, 0);
  expect("right bar", 122, 40, 0);

  // Half black over the game, as a dialog's dim: blended, where the server's own update would show black.
  const auto dim = layers->add();
  layers->place(dim, 0, 0, 72, 128, 72, 128);
  put(*layers, dim, 0x80000000, 0, 0, 72, 128);
  expect("dimmed game", 64, 5, 0x102030);
  fill(window, 0x406080, 0, 0, 72, 64);
  expect("a new frame below the dim", 64, 5, 0x203040);

  // A pop-up at (8, 8), 16x16, then only part of it changed.
  const auto popup = layers->add();
  layers->place(popup, 8, 8, 16, 16, 16, 16);
  put(*layers, popup, 0xffff0000, 0, 0, 16, 16);
  put(*layers, popup, 0xff00ff00, 8, 0, 8, 16);
  expect("pop-up", int(left + 11 * scale), int(12 * scale), 0xff0000);
  expect("changed part of it", int(left + 21 * scale), int(12 * scale), 0x00ff00);
  layers->below(popup, game);
  expect("pop-up below the game", int(left + 11 * scale), int(12 * scale), 0x203040);
  layers->visible(dim, false);
  expect("dim hidden", 64, 5, 0x406080);
  layers->remove(game);
  expect("game removed", 64, 5, 0);
  expect("pop-up uncovered", int(left + 11 * scale), int(12 * scale), 0xff0000);

  // A translucent window layer, a buffer smaller than its frame, and the host window growing.
  layers->remove(popup);
  layers->fit(1, 0, 0);
  const auto content = layers->add_bottom();
  layers->place(content, 0, 0, 200, 100, 200, 100);
  fill(layers->window(content, true), 0x204060, 0, 0, 200, 100);
  const auto dialog = layers->add();
  layers->place(dialog, 100, 0, 100, 100, 50, 50);
  fill(layers->window(dialog, false), 0x80000000, 0, 0, 50, 50);
  XResizeWindow(display, host, 200, 100);
  XSync(display, False);
  expect("main content in the grown window", 50, 95, 0x204060);
  expect("translucent window scaled over it", 195, 95, 0x102030);

  layers->close();
  layers->place(dialog, 0, 0, 1, 1, 1, 1);  // nothing, after close
  XDestroyWindow(display, host);
  XCloseDisplay(display);
  if (failures) return 1;
  std::puts("ANDROID_X11_LAYERS_OK");
  return 0;
}
