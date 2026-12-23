#if defined(BIFROST_USE_SDL3)
#include "System/Android/Window/X11Layers.hpp"
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/composite.h>
#include <X11/extensions/damagewire.h>
#include <X11/extensions/render.h>
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <exception>
#include <mutex>
#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace frost {
namespace {
// libXrender, libXcomposite and libXdamage are opened at run time: a Wayland desktop may not have them, and declaring the
// few calls used here keeps their development packages out of the build. The layouts are those libraries' public ABI.
struct RenderAttributes {  // XRenderPictureAttributes
  int repeat;
  Picture alpha_map;
  int alpha_x_origin, alpha_y_origin, clip_x_origin, clip_y_origin;
  Pixmap clip_mask;
  Bool graphics_exposures;
  int subwindow_mode, poly_edge, poly_mode;
  Atom dither;
  Bool component_alpha;
};
struct RenderColor { unsigned short red, green, blue, alpha; };  // XRenderColor
struct RenderTransform { int matrix[3][3]; };                    // XTransform, 16.16 fixed point
struct DamageEvent {                                             // XDamageNotifyEvent
  int type;
  unsigned long serial;
  Bool send_event;
  Display *display;
  Drawable drawable;
  XID damage;
  int level;
  Bool more;
  Time timestamp;
  XRectangle area, geometry;
};
struct Extensions {
  Bool (*RenderQuery)(Display *, int *, int *) = nullptr;
  void *(*FindVisualFormat)(Display *, const Visual *) = nullptr;
  void *(*FindStandardFormat)(Display *, int) = nullptr;
  Picture (*CreatePicture)(Display *, Drawable, const void *, unsigned long, const RenderAttributes *) = nullptr;
  void (*FreePicture)(Display *, Picture) = nullptr;
  void (*SetTransform)(Display *, Picture, RenderTransform *) = nullptr;
  void (*SetFilter)(Display *, Picture, const char *, int *, int) = nullptr;
  void (*SetClip)(Display *, Picture, int, int, const XRectangle *, int) = nullptr;
  void (*Fill)(Display *, int, Picture, const RenderColor *, int, int, unsigned, unsigned) = nullptr;
  void (*Composite)(Display *, int, Picture, Picture, Picture, int, int, int, int, int, int, unsigned, unsigned) = nullptr;
  Bool (*CompositeQuery)(Display *, int *, int *) = nullptr;
  void (*Redirect)(Display *, Window, int) = nullptr;
  Bool (*DamageQuery)(Display *, int *, int *) = nullptr;
  XID (*DamageCreate)(Display *, Drawable, int) = nullptr;
  void (*DamageDestroy)(Display *, XID) = nullptr;
  void (*DamageSubtract)(Display *, XID, XID, XID) = nullptr;
  bool ready = false;

  Extensions() {
    // Never closed: Xlib keeps the extensions' hooks for as long as a connection that used them.
    void *render = dlopen("libXrender.so.1", RTLD_NOW | RTLD_LOCAL);
    void *composite = dlopen("libXcomposite.so.1", RTLD_NOW | RTLD_LOCAL);
    void *damage = dlopen("libXdamage.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!render || !composite || !damage) return;
    ready = resolve(render, "XRenderQueryExtension", RenderQuery) &&
            resolve(render, "XRenderFindVisualFormat", FindVisualFormat) &&
            resolve(render, "XRenderFindStandardFormat", FindStandardFormat) &&
            resolve(render, "XRenderCreatePicture", CreatePicture) &&
            resolve(render, "XRenderFreePicture", FreePicture) &&
            resolve(render, "XRenderSetPictureTransform", SetTransform) &&
            resolve(render, "XRenderSetPictureFilter", SetFilter) &&
            resolve(render, "XRenderSetPictureClipRectangles", SetClip) &&
            resolve(render, "XRenderFillRectangle", Fill) &&
            resolve(render, "XRenderComposite", Composite) &&
            resolve(composite, "XCompositeQueryExtension", CompositeQuery) &&
            resolve(composite, "XCompositeRedirectWindow", Redirect) &&
            resolve(damage, "XDamageQueryExtension", DamageQuery) &&
            resolve(damage, "XDamageCreate", DamageCreate) &&
            resolve(damage, "XDamageDestroy", DamageDestroy) &&
            resolve(damage, "XDamageSubtract", DamageSubtract);
  }
  template <typename Fn> static bool resolve(void *library, const char *name, Fn &fn) {
    fn = reinterpret_cast<Fn>(dlsym(library, name));
    return fn != nullptr;
  }
};
const Extensions &extensions() {
  static const Extensions loaded;
  return loaded;
}
constexpr int kStandardArgb32 = 0;  // PictStandardARGB32
bool rgb_masks(const Visual *visual) {
  return visual && visual->red_mask == 0xff0000 && visual->green_mask == 0xff00 && visual->blue_mask == 0xff;
}
struct Layer {
  X11Layers::Id id = 0;
  bool bottom = false, shown = true, opaque = false;
  int32_t x = 0, y = 0, w = 0, h = 0;    // app pixels
  int32_t buffer_w = 0, buffer_h = 0;
  // What it shows: a window something else renders into, or a pixmap put() fills. Neither while it is empty. A pixmap
  // of another size than the buffer is shown stretched until the next put() replaces it.
  int32_t content_w = 0, content_h = 0;
  Window window = 0;
  Pixmap pixmap = 0;
  Picture picture = 0;
  GC gc = nullptr;
  XID damage = 0;
};
}  // namespace

struct X11Layers::State {
  const Extensions &x = extensions();
  // Every use of the connection and of the layers. Xlib queues events while it waits for a reply, so each call that
  // ends here handles what is queued (update) instead of leaving it for a poll() that would not wake.
  std::mutex mu;
  Display *display = nullptr;
  Window host = 0;
  Visual *visual = nullptr, *argb_visual = nullptr;
  int depth = 0, damage_event = 0;
  Colormap colormap = 0, argb_colormap = 0;
  void *format = nullptr, *argb_format = nullptr;
  GC copy_gc = nullptr;
  Pixmap back = 0;
  Picture back_picture = 0;
  int32_t host_w = 0, host_h = 0;
  double scale = 1.0, offset_x = 0.0, offset_y = 0.0;
  std::vector<Layer> layers;  // bottom to top
  Id next_id = 0;
  PixelBox dirty;             // host window pixels to draw again
  int wake = -1;
  std::thread thread;

  Layer *find(Id id) {
    for (Layer &layer : layers) if (layer.id == id) return &layer;
    return nullptr;
  }
  // Where a layer shows in the host window.
  PixelBox shown_box(const Layer &layer) const {
    if (layer.bottom) return PixelBox::of(0, 0, layer.w, layer.h);
    return PixelBox::of(std::lround(layer.x * scale + offset_x), std::lround(layer.y * scale + offset_y),
                        std::max(1L, std::lround(layer.w * scale)), std::max(1L, std::lround(layer.h * scale)));
  }
  void touch(const Layer &layer) { if (layer.shown && layer.picture) dirty.unite(shown_box(layer)); }
  void touch_all() { dirty = PixelBox::of(0, 0, host_w, host_h); }

  // The picture's scaling: XRender maps a drawn pixel back to the buffer.
  void apply_scale(Layer &layer) {
    if (!layer.picture) return;
    const PixelBox box = shown_box(layer);
    const bool scaled = box.width() != layer.content_w || box.height() != layer.content_h;
    auto fixed = [](double v) { return int(std::lround(v * 65536.0)); };
    RenderTransform transform = {{{fixed(double(layer.content_w) / box.width()), 0, 0},
                                  {0, fixed(double(layer.content_h) / box.height()), 0}, {0, 0, fixed(1.0)}}};
    x.SetTransform(display, layer.picture, &transform);
    x.SetFilter(display, layer.picture, scaled ? "bilinear" : "nearest", nullptr, 0);
  }
  void attach_picture(Layer &layer, Drawable drawable, const void *picture_format) {
    RenderAttributes attributes{};
    attributes.repeat = RepeatPad;  // a scaled edge samples past the buffer, where nothing would darken it
    layer.picture = x.CreatePicture(display, drawable, picture_format, CPRepeat, &attributes);
    layer.gc = XCreateGC(display, drawable, 0, nullptr);
    layer.content_w = layer.buffer_w; layer.content_h = layer.buffer_h;
    apply_scale(layer);
  }
  void drop_content(Layer &layer) {
    if (layer.damage) x.DamageDestroy(display, layer.damage);
    if (layer.picture) x.FreePicture(display, layer.picture);
    if (layer.gc) XFreeGC(display, layer.gc);
    if (layer.pixmap) XFreePixmap(display, layer.pixmap);
    if (layer.window) XDestroyWindow(display, layer.window);
    layer.damage = 0; layer.picture = 0; layer.gc = nullptr; layer.pixmap = 0; layer.window = 0;
  }
  bool make_window(Layer &layer, bool opaque) {
    const bool alpha = !opaque && argb_visual;
    XSetWindowAttributes attributes{};
    attributes.colormap = alpha ? argb_colormap : colormap;
    attributes.background_pixel = 0;
    attributes.border_pixel = 0;               // required when the depth differs from the parent's
    attributes.bit_gravity = NorthWestGravity;  // a resize keeps the last frame until the next one
    // It selects no input, so pointer and keys go to the host window.
    layer.window = XCreateWindow(display, host, 0, 0, unsigned(layer.buffer_w), unsigned(layer.buffer_h), 0,
                                 alpha ? 32 : depth, InputOutput, alpha ? argb_visual : visual,
                                 CWColormap | CWBackPixel | CWBorderPixel | CWBitGravity, &attributes);
    if (!layer.window) return false;
    layer.opaque = !alpha;
    x.Redirect(display, layer.window, CompositeRedirectManual);
    XMapWindow(display, layer.window);
    attach_picture(layer, layer.window, alpha ? argb_format : format);
    layer.damage = x.DamageCreate(display, layer.window, XDamageReportNonEmpty);
    XSync(display, False);  // the server has the window before EGL, on another connection, asks for it
    return true;
  }
  bool make_pixmap(Layer &layer) {
    if (!argb_format) return false;
    layer.pixmap = XCreatePixmap(display, host, unsigned(layer.buffer_w), unsigned(layer.buffer_h), 32);
    layer.opaque = false;
    attach_picture(layer, layer.pixmap, argb_format);
    const RenderColor clear{};
    x.Fill(display, PictOpSrc, layer.picture, &clear, 0, 0, unsigned(layer.buffer_w), unsigned(layer.buffer_h));
    return true;
  }
  void set_host_size(int32_t w, int32_t h) {
    if (w <= 0 || h <= 0 || (w == host_w && h == host_h && back)) return;
    if (back_picture) x.FreePicture(display, back_picture);
    if (back) XFreePixmap(display, back);
    host_w = w; host_h = h;
    back = XCreatePixmap(display, host, unsigned(w), unsigned(h), unsigned(depth));
    back_picture = x.CreatePicture(display, back, format, 0, nullptr);
    touch_all();
  }
  // Draw what changed: into a buffer first, so the desktop never sees a frame with some of its layers missing.
  void draw() {
    const PixelBox box = dirty.clipped(host_w, host_h);
    dirty = {};
    if (box.empty()) return;
    XRectangle clip{short(box.x0), short(box.y0), static_cast<unsigned short>(box.width()),
                    static_cast<unsigned short>(box.height())};
    x.SetClip(display, back_picture, 0, 0, &clip, 1);
    // Nothing below an opaque layer that covers the whole box shows.
    size_t first = 0;
    bool covered = false;
    for (size_t i = layers.size(); i-- > 0 && !covered;) {
      const Layer &layer = layers[i];
      if (!layer.shown || !layer.picture || !layer.opaque) continue;
      const PixelBox at = shown_box(layer);
      if (at.x0 <= box.x0 && at.y0 <= box.y0 && at.x1 >= box.x1 && at.y1 >= box.y1) { first = i; covered = true; }
    }
    if (!covered) {
      const RenderColor black{0, 0, 0, 0xffff};
      x.Fill(display, PictOpSrc, back_picture, &black, box.x0, box.y0, unsigned(box.width()), unsigned(box.height()));
    }
    for (size_t i = first; i < layers.size(); ++i) {
      const Layer &layer = layers[i];
      if (!layer.shown || !layer.picture) continue;
      const PixelBox at = shown_box(layer);
      x.Composite(display, layer.opaque ? PictOpSrc : PictOpOver, layer.picture, 0, back_picture, 0, 0, 0, 0,
                  at.x0, at.y0, unsigned(at.width()), unsigned(at.height()));
    }
    XCopyArea(display, back, host, copy_gc, box.x0, box.y0, unsigned(box.width()), unsigned(box.height()), box.x0, box.y0);
  }
  // Handle the events that have arrived, then draw. The caller holds mu.
  void update() {
    while (XPending(display)) {
      XEvent event;
      XNextEvent(display, &event);
      if (event.type == damage_event + XDamageNotify) {
        DamageEvent change;
        std::memcpy(&change, &event, sizeof change);
        for (Layer &layer : layers) {
          if (layer.damage != change.damage) continue;
          x.DamageSubtract(display, change.damage, 0, 0);  // the next change reports again
          touch(layer);
        }
      } else if (event.type == ConfigureNotify && event.xconfigure.window == host) {
        set_host_size(event.xconfigure.width, event.xconfigure.height);
      } else if (event.type == Expose && event.xexpose.window == host) {
        dirty.unite(PixelBox::of(event.xexpose.x, event.xexpose.y, event.xexpose.width, event.xexpose.height));
      }
    }
    draw();
    XFlush(display);
  }
  void run() {
    pollfd ready[2] = {{ConnectionNumber(display), POLLIN, 0}, {wake, POLLIN, 0}};
    for (;;) {
      if (poll(ready, 2, -1) < 0) {
        if (errno == EINTR) continue;
        return;
      }
      if (ready[1].revents) return;
      std::lock_guard lock(mu);
      update();
    }
  }
  bool open(Display *shared, Window window) {
    host = window;
    if (!x.ready) {
      std::fprintf(stderr, "[android-window] X11 needs libXrender, libXcomposite and libXdamage\n");
      return false;
    }
    display = XOpenDisplay(DisplayString(shared));
    if (!display) {
      std::fprintf(stderr, "[android-window] no second connection to the X server\n");
      return false;
    }
    int event = 0, error = 0;
    if (!x.RenderQuery(display, &event, &error) || !x.CompositeQuery(display, &event, &error) ||
        !x.DamageQuery(display, &damage_event, &error)) {
      std::fprintf(stderr, "[android-window] the X server lacks Render, Composite or Damage\n");
      return false;
    }
    XWindowAttributes attributes{};
    if (!XGetWindowAttributes(display, host, &attributes) || !rgb_masks(attributes.visual) || attributes.depth < 24)
      return false;
    visual = attributes.visual; depth = attributes.depth; colormap = attributes.colormap;
    format = x.FindVisualFormat(display, visual);
    argb_format = x.FindStandardFormat(display, kStandardArgb32);
    if (!format || !argb_format) return false;
    XVisualInfo argb{};
    if (XMatchVisualInfo(display, XScreenNumberOfScreen(attributes.screen), 32, TrueColor, &argb) &&
        rgb_masks(argb.visual)) {
      argb_visual = argb.visual;
      argb_colormap = XCreateColormap(display, host, argb_visual, AllocNone);
    }
    XGCValues values{};
    values.subwindow_mode = IncludeInferiors;
    values.graphics_exposures = False;
    copy_gc = XCreateGC(display, host, GCSubwindowMode | GCGraphicsExposures, &values);
    XSelectInput(display, host, StructureNotifyMask | ExposureMask);
    set_host_size(attributes.width, attributes.height);
    wake = eventfd(0, EFD_CLOEXEC);
    if (wake < 0) return false;
    // Guest signals are for guest threads: this one takes none.
    sigset_t all, previous;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &previous);
    try { thread = std::thread([this] { run(); }); } catch (const std::exception &) {}
    pthread_sigmask(SIG_SETMASK, &previous, nullptr);
    return thread.joinable();
  }
  void close() {
    if (thread.joinable()) {
      const uint64_t one = 1;
      while (write(wake, &one, sizeof one) < 0 && errno == EINTR) {}
      thread.join();
    }
    std::lock_guard lock(mu);
    if (wake >= 0) ::close(wake);
    wake = -1;
    if (!display) return;
    for (Layer &layer : layers) drop_content(layer);
    layers.clear();
    XCloseDisplay(display);  // frees the rest
    display = nullptr;
  }
};

std::shared_ptr<X11Layers> X11Layers::create(Display *display, Window host) {
  auto state = std::make_unique<State>();
  const bool open = state->open(display, host);
  std::shared_ptr<X11Layers> layers(new X11Layers(std::move(state)));
  return open ? layers : nullptr;
}
X11Layers::X11Layers(std::unique_ptr<State> state) : state_(std::move(state)) {}
X11Layers::~X11Layers() { close(); }
void X11Layers::close() { state_->close(); }

void X11Layers::fit(double scale, double x, double y) {
  State &s = *state_;
  std::lock_guard lock(s.mu);
  if (!s.display || scale <= 0 || (s.scale == scale && s.offset_x == x && s.offset_y == y)) return;
  s.scale = scale; s.offset_x = x; s.offset_y = y;
  for (Layer &layer : s.layers) s.apply_scale(layer);
  s.touch_all();
  s.update();
}
X11Layers::Id X11Layers::add() {
  State &s = *state_;
  std::lock_guard lock(s.mu);
  if (!s.display) return 0;
  s.layers.emplace_back().id = ++s.next_id;
  return s.next_id;
}
X11Layers::Id X11Layers::add_bottom() {
  State &s = *state_;
  std::lock_guard lock(s.mu);
  if (!s.display) return 0;
  Layer layer;
  layer.id = ++s.next_id;
  layer.bottom = true;
  s.layers.insert(s.layers.begin(), layer);
  return s.next_id;
}
void X11Layers::remove(Id id) {
  State &s = *state_;
  std::lock_guard lock(s.mu);
  Layer *layer = s.display ? s.find(id) : nullptr;
  if (!layer) return;
  s.touch(*layer);
  s.drop_content(*layer);
  s.layers.erase(s.layers.begin() + (layer - s.layers.data()));
  s.update();
}
void X11Layers::below(Id id, Id sibling) {
  State &s = *state_;
  std::lock_guard lock(s.mu);
  if (!s.display || id == sibling || !s.find(id) || !s.find(sibling)) return;
  const Layer moved = *s.find(id);
  s.layers.erase(s.layers.begin() + (s.find(id) - s.layers.data()));
  s.layers.insert(s.layers.begin() + (s.find(sibling) - s.layers.data()), moved);
  s.touch(moved);
  s.update();
}
void X11Layers::visible(Id id, bool shown) {
  State &s = *state_;
  std::lock_guard lock(s.mu);
  Layer *layer = s.display ? s.find(id) : nullptr;
  if (!layer || layer->shown == shown) return;
  // The window stays mapped, so whatever renders into it keeps its pace.
  layer->shown = true;
  s.touch(*layer);
  layer->shown = shown;
  s.update();
}
void X11Layers::place(Id id, int32_t x, int32_t y, int32_t w, int32_t h, int32_t buffer_w, int32_t buffer_h) {
  State &s = *state_;
  std::lock_guard lock(s.mu);
  Layer *layer = s.display ? s.find(id) : nullptr;
  if (!layer || w <= 0 || h <= 0 || buffer_w <= 0 || buffer_h <= 0) return;
  if (layer->x == x && layer->y == y && layer->w == w && layer->h == h && layer->buffer_w == buffer_w &&
      layer->buffer_h == buffer_h) return;
  s.touch(*layer);
  const bool resized = layer->buffer_w != buffer_w || layer->buffer_h != buffer_h;
  layer->x = x; layer->y = y; layer->w = w; layer->h = h;
  layer->buffer_w = buffer_w; layer->buffer_h = buffer_h;
  if (resized && layer->window) {
    XResizeWindow(s.display, layer->window, unsigned(buffer_w), unsigned(buffer_h));
    XSync(s.display, False);  // the server has the new size before EGL asks for it
    layer->content_w = buffer_w; layer->content_h = buffer_h;
  }
  s.apply_scale(*layer);
  s.touch(*layer);
  s.update();
}
Window X11Layers::window(Id id, bool opaque) {
  State &s = *state_;
  std::lock_guard lock(s.mu);
  Layer *layer = s.display ? s.find(id) : nullptr;
  if (!layer || layer->buffer_w <= 0) return 0;
  if (!layer->window) {
    s.drop_content(*layer);
    if (!s.make_window(*layer, opaque)) return 0;
    s.update();
  }
  return layer->window;
}
int X11Layers::put(Id id, const PixelBox &box, const uint32_t *pixels) {
  State &s = *state_;
  std::lock_guard lock(s.mu);
  Layer *layer = s.display ? s.find(id) : nullptr;
  if (!layer) return -ENODEV;
  if (box.empty()) return 0;
  if (layer->pixmap && (layer->content_w != layer->buffer_w || layer->content_h != layer->buffer_h))
    s.drop_content(*layer);
  if (!layer->window && !layer->pixmap && (layer->buffer_w <= 0 || !s.make_pixmap(*layer))) return -ENOMEM;
  const int pixel_depth = layer->window && layer->opaque ? s.depth : 32;
  XImage *image = XCreateImage(s.display, s.visual, unsigned(pixel_depth), ZPixmap, 0,
                               reinterpret_cast<char *>(const_cast<uint32_t *>(pixels)), unsigned(box.width()),
                               unsigned(box.height()), 32, box.width() * 4);
  if (!image) return -ENOMEM;
  XPutImage(s.display, layer->window ? layer->window : layer->pixmap, layer->gc, image, 0, 0, box.x0, box.y0,
            unsigned(box.width()), unsigned(box.height()));
  image->data = nullptr;  // the caller's
  XDestroyImage(image);
  if (layer->pixmap) s.touch(*layer);  // a window reports its own damage
  s.update();
  return 0;
}
}  // namespace frost
#endif
