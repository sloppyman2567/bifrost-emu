// The X11 layers against a real X server: where a fitted layer shows, scaling, blending, stacking, frames another
// connection draws, as EGL's does, and when a window manager's resize request is answered. Reads back its own small window,
// which takes no focus. Skips without an X server.
#include "System/Android/Window/X11Layers.hpp"
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/sync.h>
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
// The test plays the window manager: a resize request (_NET_WM_SYNC_REQUEST), then the new size.
void ask(X11Layers &layers, unsigned number, int w, int h) {
  XEvent event{};
  event.xclient.type = ClientMessage;
  event.xclient.window = host;
  event.xclient.message_type = XInternAtom(display, "WM_PROTOCOLS", False);
  event.xclient.format = 32;
  event.xclient.data.l[0] = long(XInternAtom(display, "_NET_WM_SYNC_REQUEST", False));
  event.xclient.data.l[2] = long(number);
  layers.host_event(event);
  XResizeWindow(display, host, unsigned(w), unsigned(h));
  XSync(display, False);
  event = {};
  event.xconfigure.type = ConfigureNotify;
  event.xconfigure.window = host;
  event.xconfigure.width = w; event.xconfigure.height = h;
  layers.host_event(event);
}
// The counter the window offers; 0 when it offers none.
XSyncCounter offered() {
  Atom type = 0, *protocols = nullptr;
  int format = 0, count = 0;
  unsigned long items = 0, left = 0;
  unsigned char *data = nullptr;
  XSyncCounter counter = 0;
  XGetWindowProperty(display, host, XInternAtom(display, "_NET_WM_SYNC_REQUEST_COUNTER", False), 0, 1, False,
                     AnyPropertyType, &type, &format, &items, &left, &data);
  if (data && items == 1 && format == 32) counter = *reinterpret_cast<unsigned long *>(data);
  if (data) XFree(data);
  bool listed = false, kept = false;
  if (XGetWMProtocols(display, host, &protocols, &count))
    for (int i = 0; i < count; ++i) {
      listed = listed || protocols[i] == XInternAtom(display, "_NET_WM_SYNC_REQUEST", False);
      kept = kept || protocols[i] == XInternAtom(display, "WM_DELETE_WINDOW", False);
    }
  if (protocols) XFree(protocols);
  return listed && kept ? counter : 0;
}
unsigned answered(XSyncCounter counter) {
  XSyncValue value{};
  XSyncQueryCounter(display, counter, &value);
  return value.lo;
}
void expect_answer(const char *what, XSyncCounter counter, unsigned want, std::chrono::milliseconds within) {
  const auto end = std::chrono::steady_clock::now() + within;
  do {
    if (answered(counter) == want) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  } while (std::chrono::steady_clock::now() < end);
  std::fprintf(stderr, "FAIL %s: the counter is %u, not %u\n", what, answered(counter), want);
  ++failures;
}
void resize_requests() {
  using std::chrono::milliseconds;
  int event = 0, error = 0, major = 3, minor = 0;
  if (!XSyncQueryExtension(display, &event, &error) || !XSyncInitialize(display, &major, &minor)) {
    std::puts("SKIP resize requests: the X server lacks Sync");
    return;
  }
  Atom close_window = XInternAtom(display, "WM_DELETE_WINDOW", False);
  XSetWMProtocols(display, host, &close_window, 1);
  XResizeWindow(display, host, 100, 60);
  XSync(display, False);
  constexpr milliseconds patience(1500);
  auto layers = X11Layers::create(display, host, patience);
  const XSyncCounter counter = layers ? offered() : 0;
  if (!counter) { std::fprintf(stderr, "FAIL no resize counter offered\n"); ++failures; return; }
  layers->fit(1, 0, 0, 100, 60);
  const auto app = layers->add();
  layers->place(app, 0, 0, 100, 60, 100, 60);
  const Window window = layers->window(app, true);
  fill(window, 0x204060, 0, 0, 100, 60);
  expect("first frame", 95, 55, 0x204060);

  // The answer comes with the app's first whole frame at the new size, not with the size, the layer's own resize or a
  // frame of the old size.
  ask(*layers, 1, 160, 90);
  layers->fit(1, 0, 0, 160, 90);
  layers->place(app, 0, 0, 160, 90, 160, 90);
  fill(window, 0x406080, 0, 0, 100, 60);
  expect("frame of the old size", 95, 55, 0x406080);
  expect_answer("waiting for the app", counter, 0, milliseconds(0));
  fill(window, 0x80c0e0, 0, 0, 160, 90);
  expect_answer("a frame of the new size", counter, 1, patience / 2);
  expect("the new size in the window", 155, 85, 0x80c0e0);

  // An app that draws nothing is waited for once; the next request is answered with the size.
  ask(*layers, 2, 170, 95);
  layers->fit(1, 0, 0, 170, 95);
  expect_answer("a silent app", counter, 2, patience * 3);
  ask(*layers, 3, 180, 100);
  layers->fit(1, 0, 0, 180, 100);
  expect_answer("a silent app's next size", counter, 3, patience / 2);

  // A fixed panel only needs its new fit.
  layers->place(app, 0, 0, 180, 100, 180, 100);
  fill(window, 0x204060, 0, 0, 180, 100);
  expect("the app caught up", 175, 95, 0x204060);
  ask(*layers, 4, 120, 50);
  expect_answer("before the fit", counter, 3, milliseconds(0));
  layers->fit(0.5, 15, 0, 120, 50);
  expect_answer("a fitted panel", counter, 4, patience / 2);
  expect("the panel in the smaller window", 100, 45, 0x204060);
  layers->close();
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
  layers->fit(scale, left, 0, 128, 80);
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
  // A dialog's window has no frame yet: what is below it still shows.
  const auto unused = layers->add();
  layers->place(unused, 0, 0, 72, 128, 72, 128);
  if (!layers->window(unused, false)) { std::puts("FAIL: no window for an empty layer"); return 1; }
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  expect("below an empty window", 64, 5, 0x102030);
  layers->remove(unused);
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
  layers->fit(1, 0, 0, 128, 80);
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
  resize_requests();
  XDestroyWindow(display, host);
  XCloseDisplay(display);
  if (failures) return 1;
  std::puts("ANDROID_X11_LAYERS_OK");
  return 0;
}
