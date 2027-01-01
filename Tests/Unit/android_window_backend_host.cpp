#include "System/Android/Surface/Surface.hpp"
#include "System/Android/Window/VulkanWindow.hpp"
#include "System/Android/Window/BufferTransform.hpp"
#include "System/Android/Window/DisplayRefresh.hpp"
#include "System/Android/Window/PixelBox.hpp"
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <cerrno>
#include <thread>
#include <utility>

namespace {
struct State {
  std::string title = "Bifrost Android";
  bool opened = false;
  int width = 0, height = 0;
  int frame_w = 0, frame_h = 0;  // the last surface_geometry frame (its buffer is width x height)
  uint32_t transform = 0;        // and its buffer transform
  bool host_resize = false;
  bool fail_open = false, fail_resize = false;
  uint64_t binding = 0x123;
  void* display = nullptr;
  bool hidden = false;
  double pixel_density = 0;  // nonzero: open() reports a scaled pixel buffer
  double refresh_hz = 0;     // the host display's refresh rate, 0 unknown
  bool swap_waits = false;   // swap_waits_for_desktop
  int open_width = 0, open_height = 0;
  std::vector<std::shared_ptr<State>> children;
  std::vector<frost::AndroidWindowEvent> events;  // returned by poll, in order
  // The desktop clipboard: poll_clipboard reports `desktop` once after it changes; set_clipboard records `copies`.
  std::string desktop;
  bool desktop_changed = false;
  std::vector<std::string> copies;
  int copy_result = 0;
  std::string picture;  // the desktop clipboard's; read_result refuses a read of it
  bool picture_changed = false;
  int read_result = 0, picture_reads = 0;
  // Popup layers the manager drew (the stats overlay is one).
  bool popups_unsupported = false;
  std::vector<uint32_t> popup_ids;
  int popup_x = 0, popup_y = 0, popup_w = 0, popup_h = 0;
  bool popup_translucent = false;
  std::vector<uint32_t> popup_2x2;
  std::vector<uint32_t> presented;  // the last present_pixels, in ARGB
  std::vector<frost::AndroidWindowGamepad> pads;  // payloads of BIFROST_WINDOW_GAMEPAD events, in order
};
class TestBackend final : public frost::AndroidWindowBackend {
public:
  explicit TestBackend(std::shared_ptr<State> state)
      : state_(std::move(state)) {}
  ~TestBackend() override { close(); }
  const char *name() const noexcept override { return "test-window"; }
  bool swap_waits_for_desktop() override { return state_->swap_waits; }
  int open(const char *, int32_t w, int32_t h) override {
    if (state_->fail_open) return -EIO;
    state_->opened = true;
    state_->open_width = w; state_->open_height = h;
    return 0;
  }
  bool pixel_size(int32_t &w, int32_t &h) override {
    if (!state_->pixel_density) return false;
    w = int32_t(state_->open_width * state_->pixel_density);
    h = int32_t(state_->open_height * state_->pixel_density);
    return true;
  }
  double pixel_density() override { return state_->pixel_density ? state_->pixel_density : 1.0; }
  double display_refresh_hz() override { return state_->refresh_hz; }
  void close() noexcept override { state_->opened = false; }
  int poll(frost::AndroidWindowEvent &event) override {
    event = {};
    if (state_->events.empty()) return 0;
    event = state_->events.front();
    state_->events.erase(state_->events.begin());
    return 1;
  }
  int resize(int32_t w, int32_t h, bool host) override {
    if (state_->fail_resize) return -ENOTSUP;
    state_->width = w;
    state_->height = h;
    state_->host_resize = host;
    return 0;
  }
  int surface_geometry(const frost::AndroidLayerGeometry &layer) override {
    state_->frame_w = layer.w; state_->frame_h = layer.h; state_->transform = layer.transform;
    return resize(layer.buffer_w, layer.buffer_h, false);
  }
  std::unique_ptr<frost::AndroidWindowBackend> create_surface(int32_t w, int32_t h) override {
    auto child = std::make_shared<State>();
    child->binding = state_->binding + state_->children.size() + 1;
    child->display = state_.get();
    auto backend = std::make_unique<TestBackend>(child);
    backend->open("layer", w, h);
    backend->resize(w, h, false);
    state_->children.push_back(child);
    return backend;
  }
  int show_popup(uint32_t id, int32_t x, int32_t y, int32_t w, int32_t h, const uint32_t *argb) override {
    if (state_->popups_unsupported) return -ENOTSUP;
    state_->popup_ids.push_back(id);
    state_->popup_x = x; state_->popup_y = y; state_->popup_w = w; state_->popup_h = h;
    if (w == 2 && h == 2) state_->popup_2x2.assign(argb, argb + 4);
    state_->popup_translucent = false;
    for (int32_t i = 0; i < w * h; ++i) state_->popup_translucent |= (argb[i] >> 24) > 0 && (argb[i] >> 24) < 255;
    return 0;
  }
  int poll_gamepad(frost::AndroidWindowGamepad &pad) override {
    if (state_->pads.empty()) return 0;
    pad = state_->pads.front();
    state_->pads.erase(state_->pads.begin());
    return 1;
  }
  int present_pixels(int32_t, int32_t, int32_t w, int32_t h, const uint32_t *pixels) override {
    if (!pixels) return -ENOTSUP;
    state_->presented.assign(pixels, pixels + w * h);
    return 0;
  }
  void set_visible(bool visible) override { state_->hidden = !visible; }
  int poll_clipboard(std::string &text) override {
    if (!state_->desktop_changed) return 0;
    state_->desktop_changed = false;
    text = state_->desktop;
    return 1;
  }
  int set_clipboard(const std::string &text) override {
    if (state_->copy_result) return state_->copy_result;
    state_->copies.push_back(text);
    state_->desktop = text;
    state_->picture.clear();
    return 0;
  }
  bool clipboard_image_offered() override { return std::exchange(state_->picture_changed, false); }
  int read_clipboard_image(std::string &png) override {
    ++state_->picture_reads;
    png = state_->picture;
    return state_->read_result;
  }
  int set_clipboard_image(std::string png) override {
    if (state_->copy_result) return state_->copy_result;
    state_->picture = std::move(png);
    state_->desktop.clear();
    return 0;
  }
  bool window_info(arm64emu::window_stats::WindowInfo &info) override {
    info.title = state_->title;
    info.w = state_->width; info.h = state_->height;
    return state_->opened;
  }
  void set_title(const char *title) override { state_->title = title; }
  frost::AndroidWindowBinding binding() override {
    return state_->opened ? frost::AndroidWindowBinding{state_->binding, state_->display ? state_->display : state_.get()}
                          : frost::AndroidWindowBinding{};
  }

private:
  std::shared_ptr<State> state_;
};
} // namespace
#define CHECK(x)                                                               \
  do {                                                                         \
    if (!(x)) {                                                                \
      std::fprintf(stderr, "backend check failed: %s\n", #x);                  \
      return 1;                                                                \
    }                                                                          \
  } while (0)
// Android buffer transforms (FLIP_H 1, FLIP_V 2, ROT_90 4) to wl_surface buffer transforms (90..270 counter-clockwise,
// 4 + n flipped): rotations map straight, a flip combined with a turn reverses the turn's direction.
static_assert(frost::wayland_buffer_transform(0) == 0 && frost::wayland_buffer_transform(4) == 1 &&
              frost::wayland_buffer_transform(3) == 2 && frost::wayland_buffer_transform(7) == 3);
static_assert(frost::wayland_buffer_transform(1) == 4 && frost::wayland_buffer_transform(2) == 6 &&
              frost::wayland_buffer_transform(5) == 7 && frost::wayland_buffer_transform(6) == 5);
static_assert(frost::wayland_buffer_transform(8 | 4) == 1);  // INVERSE_DISPLAY is ignored
// A converted frame's region (TurnedRegion): each shown pixel comes from where the transform's matrix moved it, around the
// layer's centre, and turn() reads only the region's own source pixels.
static bool turned_regions_match() {
  for (uint32_t transform = 0; transform < 8; ++transform) {
    const frost::TurnedRegion region{transform, 7, 4, 2, 1, 4, 2};
    const int64_t sw = region.source_layer_width(), sh = region.source_layer_height();
    const int64_t w = region.source_width(), h = region.source_height();
    const auto origin = region.source_origin();
    std::vector<uint32_t> from(w * h), to(region.width * region.height);
    for (int64_t y = 0; y < h; ++y)
      for (int64_t x = 0; x < w; ++x) from[y * w + x] = uint32_t((origin.y + y) * 100 + origin.x + x);
    region.turn(from.data(), w, to.data());
    const auto m = frost::android_transform_matrix(transform);
    for (int64_t y = 0; y < region.height; ++y)
      for (int64_t x = 0; x < region.width; ++x) {
        const int64_t value = to[y * region.width + x], cx = 2 * (value % 100) + 1 - sw, cy = 2 * (value / 100) + 1 - sh;
        if (m.a * cx + m.b * cy != 2 * (region.left + x) + 1 - region.layer_width ||
            m.c * cx + m.d * cy != 2 * (region.top + y) + 1 - region.layer_height) return false;
      }
  }
  return true;
}
int main() {
  CHECK(turned_regions_match());
  // Window stats are opt-in; the default layout (mode 2) is the title and the in-window overlay.
  setenv("BIFROST_WINDOW_STATS", "1", 1);
  unsetenv("BIFROST_WINDOW_STATS_MODE");
  auto &manager = frost::AndroidSurfaceManager::instance();
  CHECK(manager.host_native_window() == 0);
  CHECK(!manager.install_window_backend(nullptr));
  auto state = std::make_shared<State>();
  CHECK(manager.install_window_backend(std::make_unique<TestBackend>(state)));
  CHECK(state->width == 800 && state->height == 600 && !state->host_resize);
  state->fail_open = true;
  CHECK(!manager.open_host_window() && !manager.ready());
  state->fail_open = false;
  CHECK(manager.open_host_window());
  CHECK(manager.ready() && manager.host_native_window() == 0x123);
  CHECK(manager.native_display() == state.get());
  CHECK(!manager.install_window_backend(
      frost::make_sdl_android_window_backend()));
  CHECK(manager.set_buffers_geometry(320, 240, 0) == 0);
  CHECK(state->width == 320 && state->height == 240 && state->host_resize);
  state->fail_resize = true;
  CHECK(manager.set_buffers_geometry(100, 200, 1) == -ENOTSUP);
  CHECK(manager.width() == 320 && manager.height() == 240 && manager.format() == 1);
  CHECK(manager.handle_host_resize(640, 480) == -ENOTSUP);
  CHECK(manager.width() == 320 && manager.height() == 240);
  state->fail_resize = false;
  CHECK(manager.set_buffers_geometry(320, 240, 2) == -ENOTSUP);
  CHECK(manager.handle_host_resize(640, 480) == 0);
  CHECK(manager.width() == 640 && manager.height() == 480 && !state->host_resize);
  CHECK(manager.set_buffers_geometry(-1, 240, 0) == -EINVAL);
  CHECK(manager.set_buffers_geometry(0, 240, 0) == -EINVAL);
  CHECK(manager.set_buffers_geometry(320, 0, 0) == -EINVAL);
  CHECK(manager.set_buffers_geometry(320, 240, -1) == -EINVAL);
  CHECK(manager.set_buffers_geometry(320, 240, 1) == 0);
  // Zero geometry drops the app's override and returns to the window's own
  // size, which the host resize above set to 640x480.
  CHECK(manager.set_buffers_geometry(0, 0, 0) == 0);
  CHECK(manager.width() == 640 && manager.height() == 480 && manager.format() == 1);
  CHECK(manager.set_buffers_geometry(320, 240, 0) == 0);
  auto primary = manager.from_surface(100);
  CHECK(primary != 0 && manager.from_surface(100) == primary);
  CHECK(state->children.size() == 1); // Managed surfaces always have their own backing.
  CHECK(manager.bind_native_window(0, primary) == -EINVAL);
  CHECK(manager.bind_native_window(0x7200010000, primary) == 0);
  CHECK(manager.surface_handle(0x7200010000) == primary);
  CHECK(manager.surface_handle(0x7200010001) == 0);
  CHECK(manager.bind_native_window(0x7200010000, primary, -1, 64) == -EINVAL);
  CHECK(manager.bind_native_window(0x7200010000, primary, 64, 0) == -EINVAL);
  CHECK(manager.bind_native_window(0x7200010000, primary, 16385, 64) == -EINVAL);
  CHECK(manager.width(primary) == 320 && manager.height(primary) == 240);
  CHECK(manager.bind_native_window(0x7200010000, primary, 64, 64) == 0);
  CHECK(manager.width(primary) == 64 && manager.height(primary) == 64);
  CHECK(manager.surface_geometry(primary, 0, 0, 320, 240, 320, 240) == 0);
  CHECK(manager.width(primary) == 320 && manager.height(primary) == 240);
  // SurfaceHolder.setFixedSize: the buffer (and ANativeWindow_getWidth) is 160x120, scaled to the 320x240 frame.
  CHECK(manager.surface_geometry(primary, 0, 0, 320, 240, 160, 120) == 0);
  CHECK(manager.width(primary) == 160 && manager.height(primary) == 120);
  CHECK(state->children[0]->width == 160 && state->children[0]->frame_w == 320 && state->children[0]->frame_h == 240);
  CHECK(manager.surface_geometry(primary, 0, 0, 320, 240, 320, 240) == 0);
  // ANativeWindow_setBuffersGeometry on a SurfaceView with a frame (Unreal's lower render resolution): only the EGL
  // buffer changes, in any format. The frame stays, later frame updates keep the buffer, zero goes back to the holder's
  // size, and ANativeWindow_getWidth keeps reporting the holder's size throughout (Unreal maps touches through it).
  CHECK(manager.native_window_geometry(primary, 200, 150, 4) == 0);
  CHECK(manager.width(primary) == 320 && manager.height(primary) == 240 && manager.format(primary) == 4);
  CHECK(state->children[0]->width == 200 && state->children[0]->height == 150);
  CHECK(state->children[0]->frame_w == 320 && state->children[0]->frame_h == 240);
  CHECK(manager.surface_geometry(primary, 0, 0, 640, 480, 640, 480) == 0);
  CHECK(manager.width(primary) == 640 && state->children[0]->width == 200 && state->children[0]->frame_w == 640);
  CHECK(manager.native_window_geometry(primary, 0, 0, 0) == 0);  // format 0: the default format again
  CHECK(manager.width(primary) == 640 && state->children[0]->width == 640 && manager.format(primary) == 1);
  CHECK(manager.native_window_geometry(primary, 16385, 64, 0) == -EINVAL);
  CHECK(manager.native_window_geometry(primary, 64, 0, 0) == -EINVAL);
  // The window itself: its desktop window keeps its size and so does ANativeWindow_getWidth.
  state->host_resize = false;
  const int32_t window_w = state->width;
  CHECK(manager.native_window_geometry(0, 100, 50, 2) == 0);
  CHECK(state->width == window_w && !state->host_resize && manager.width() == 320 && manager.format() == 2);
  CHECK(manager.native_window_geometry(0, 0, 0, 1) == 0);
  // The perform hook (op 29), with Surface's rules: the requested size beats the user size, which beats the holder's;
  // disconnect clears the requested size and the transform and keeps the user size.
  CHECK(manager.native_window_perform(primary, 15, 300, 200) == 0);  // SET_BUFFERS_USER_DIMENSIONS
  CHECK(state->children[0]->width == 300 && manager.width(primary) == 640);
  CHECK(manager.native_window_perform(primary, 8, 100, 50) == 0);    // SET_BUFFERS_DIMENSIONS
  CHECK(state->children[0]->width == 100 && state->children[0]->height == 50);
  CHECK(manager.native_window_perform(primary, 6, 4 | 8, 0) == 0);   // SET_BUFFERS_TRANSFORM ROT_90 | INVERSE_DISPLAY
  CHECK(state->children[0]->transform == 4);
  CHECK(manager.native_window_perform(primary, 14, 1, 0) == 0);      // API_DISCONNECT
  CHECK(state->children[0]->width == 300 && state->children[0]->transform == 0);
  CHECK(manager.native_window_perform(primary, 15, 0, 0) == 0);
  CHECK(state->children[0]->width == 640 && state->children[0]->frame_w == 640);
  CHECK(manager.native_window_perform(primary, 15, 10, 0) == -EINVAL);
  CHECK(manager.native_window_perform(primary, 3, 0, 0) == -EINVAL);  // SET_CROP is not mirrored
  CHECK(manager.native_window_perform(0x1234, 15, 10, 10) == -EINVAL);
  // A Vulkan app's frames: one per boundary of the display clock, unpaced once its swapchain is MAILBOX. A backend without
  // a layer for a swapchain, and a surface that is gone, refuse them, and the app's pixels are copied instead.
  {
    using M = frost::AndroidSurfaceManager;
    (void)manager.vulkan_deadline(primary);
    const int64_t first = manager.vulkan_deadline(primary);
    CHECK(first > 0 && manager.vulkan_deadline(primary) == first + manager.vsync_period_ns());
    CHECK(manager.native_window_perform(primary, M::kSwapInterval, 0, 0) == 0 && manager.vulkan_deadline(primary) == 0);
    CHECK(manager.native_window_perform(primary, M::kSwapInterval, 1, 0) == 0 && manager.vulkan_deadline(0x1234) == 0);
    CHECK(manager.present_vulkan(primary, {}, {}) == -ENOTSUP && manager.present_vulkan(0x1234, {}, {}) == -ENODEV);
    manager.drain_vulkan(primary);
  }
  // ValidateFrameRate: DEFAULT, FIXED_SOURCE and GTE (2) are an app's choices; others fail.
  CHECK(manager.set_frame_rate(primary, 60.0f, 2, 0) == 0);
  CHECK(manager.set_frame_rate(primary, 60.0f, 3, 0) == -EINVAL);
  CHECK(manager.surface_geometry(primary, 0, 0, 320, 240, 320, 240) == 0);
  auto layer = manager.from_surface(200);
  CHECK(layer != 0 && layer != primary);
  CHECK(!manager.surface_opaque(primary) && !manager.surface_opaque(layer));
  CHECK(manager.set_surface_opaque(primary, true) == 0);
  CHECK(manager.surface_opaque(primary) && !manager.surface_opaque(layer));
  CHECK(manager.set_surface_opaque(0, true) == -EINVAL);
  CHECK(manager.host_native_window(layer) != manager.host_native_window(primary));
  CHECK(manager.set_buffers_geometry(123, 45, 1, layer) == 0);
  CHECK(manager.width(layer) == 123 && manager.height(layer) == 45);
  CHECK(manager.width(primary) == 320 && manager.height(primary) == 240);
  manager.register_egl_surface(900, layer);
  CHECK(!manager.present_egl_surface(901));
  CHECK(manager.present_egl_surface(900));
  {
    // Present pacing: a frame reaches the host at a boundary of the display clock, one per boundary (every second
    // one with swap interval 2); an unknown surface and swap interval 0 are not paced. A backend that cannot tell
    // the display's rate gets 60 Hz.
    const int64_t period = manager.vsync_period_ns();
    CHECK(period == std::llround(1e9 / 60.0) && period == frost::AndroidSurfaceManager::kDefaultVsyncPeriodNs);
    CHECK(manager.present_deadline(901, 1) == 0);
    CHECK(manager.present_deadline(900, 0) == 0);
    // Only a surface whose swap would wait for the desktop (Wayland) has the host's own interval turned off.
    CHECK(!manager.paces_without_host(900) && !manager.paces_without_host(901));
    for (auto &child : state->children) child->swap_waits = true;
    CHECK(manager.paces_without_host(900) && !manager.paces_without_host(901));
    for (auto &child : state->children) child->swap_waits = false;
    (void)manager.present_deadline(900, 1);  // takes the current or next boundary
    const int64_t first = manager.present_deadline(900, 1), second = manager.present_deadline(900, 1);
    CHECK(first > 0 && first % period == 0 && second == first + period);
    CHECK(manager.present_deadline(900, 2) == second + 2 * period);
    // A frame in time for its boundary waits for it; one that missed it by more than the slack goes at once and
    // takes the next boundary, and the frame after that is paced again.
    using P = frost::PresentPacer;
    const int64_t base = 1000 * period;
    int64_t last = 0;
    CHECK(P::tick_slot(base + 2000000, period, 1, last) == base + period && last == base + period);
    CHECK(P::tick_slot(base + period + 3000000, period, 1, last) == base + 2 * period);
    CHECK(P::tick_slot(base + 3 * period + P::kSlackNs, period, 1, last) == base + 3 * period);
    const int64_t late = base + 4 * period + P::kSlackNs + 1;
    CHECK(P::tick_slot(late, period, 1, last) == late && last == base + 5 * period);
    CHECK(P::tick_slot(late + 1000, period, 2, last) == base + 7 * period);
    // A game that sleeps until 1/30 s after each frame began (Battle Cats) is never held at 60 Hz: holding it to
    // the next boundary whenever it ran a little past one turned a 30 FPS game into a mix of 33 and 50 ms frames.
    int64_t now = base + 100 * period + 300000;
    last = 0;
    (void)P::tick_slot(now, period, 1, last);
    for (int frame = 0; frame < 120; ++frame) {
      now += 33333333 + 400000;
      CHECK(P::tick_slot(now, period, 1, last) <= now);  // never waits
    }
    // Two games at 30 FPS whose work varies by up to 3 ms a frame. One starts its frames on our ticks: they go out evenly.
    // The other sleeps to 1/30 s after its last frame went out: it moves against the ticks, which alone decide.
    for (const bool sleeps : {false, true}) {
      P pacer;
      int64_t start = base, shown = 0, uneven = 0, tick = 0;
      for (int frame = 0; frame < 400; ++frame) {
        const int64_t ready = start + 9000000 + (frame * 7919 % 300) * 10000;
        const int64_t slot = pacer.slot(ready, period, 1), out = std::max(ready, slot);
        if (sleeps) CHECK(slot == P::tick_slot(ready, period, 1, tick));
        else if (frame >= 100) {
          CHECK(out - ready <= P::kLongestHoldNs);
          uneven += std::abs(out - shown - 2 * period) > 500000;
        }
        shown = out;
        start = sleeps ? out - 9000000 + 33333333 + 400000 - 1500000 : start + 2 * period;
      }
      CHECK(uneven < 30);
    }
    // A game that freezes for a while now and then, as in loading, keeps its beat: the freezes aren't the holding's doing.
    {
      P pacer;
      int64_t start = base, shown = 0, uneven = 0;
      for (int frame = 0; frame < 400; ++frame) {
        const int64_t ready = start + 9000000 + (frame * 7919 % 300) * 10000, out = std::max(ready, pacer.slot(ready, period, 1));
        const bool frozen = frame >= 40 && frame < 200 && frame % 8 == 0;
        if (frame >= 240) uneven += std::abs(out - shown - 2 * period) > 500000;
        shown = out;
        start += (frozen ? 12 : 2) * period;
      }
      CHECK(uneven < 16);
    }
    // At 60 FPS the ticks alone decide, and a game that loses a tick whenever it is held is soon left alone.
    {
      P paced;
      int64_t tick = 0, now60 = base + 5000000;
      for (int frame = 0; frame < 200; ++frame, now60 += period)
        CHECK(paced.slot(now60, period, 1) == P::tick_slot(now60, period, 1, tick));
      P tight;
      int64_t ready = base + 15000000, held = 0;
      for (int frame = 0; frame < 300; ++frame) {
        const int64_t out = std::max(ready, tight.slot(ready, period, 1));
        held += out > ready;
        ready += (out > ready ? 3 : 2) * period + (frame % 2 ? 900000 : -900000);
      }
      CHECK(held > 0 && held < 30);
    }
  }
  manager.pump_host_events(nullptr);
  CHECK(state->title.find("OpenGL ES") != std::string::npos);
  CHECK(state->title.find("frame 1") != std::string::npos);
  // The stats overlay is drawn into the window as a translucent popup near its top-left corner, once per
  // update (not on every pump), and never under a guest popup's id.
  CHECK(state->popup_ids.size() == 1 && state->popup_ids[0] == 0xFFFF0001u);
  CHECK(state->popup_x > 0 && state->popup_x == state->popup_y);
  manager.pump_host_events(nullptr);
  CHECK(state->popup_ids.size() == 1);
  {
    // A backend that cannot update part of a layer shows the whole popup for update_popup.
    const uint32_t pixels[4] = {0xff000000u, 0, 0, 0};
    CHECK(manager.update_popup(7, 3, 4, 2, 2, pixels, 0, 0, 1, 1) == 0);
    CHECK(state->popup_ids.size() == 2 && state->popup_ids.back() == 7 && state->popup_w == 2 && state->popup_x == 3);
    // Surface rows have premultiplied RGBA bytes, padding, and no trailing padding on the last row.
    // A straight-ARGB plugin must see the full image even for a one-pixel change.
    const uint32_t rgba[] = {0x80004080u, 0xffff0000u, 0xdeadbeefu, 0, 0xff0000ffu};
    CHECK(manager.update_popup(7, 3, 4, 2, 2, rgba, 1, 1, 1, 1, 3) == 0);
    CHECK(state->popup_2x2 == std::vector<uint32_t>({0x80ff8000u, 0xff0000ffu, 0, 0xffff0000u}));
    state->popup_ids.pop_back();
    manager.remove_popup(7);
    state->popup_ids.pop_back();
  }
  CHECK(manager.set_surface_opaque(layer, true) == -EBUSY);
  CHECK(manager.set_surface_opaque(layer, false) == 0);
  manager.release(layer);
  CHECK(manager.host_native_window(layer) != 0 && state->children[1]->opened);
  manager.destroy_egl_surface(900);
  CHECK(!manager.present_egl_surface(900));
  CHECK(manager.present_deadline(900, 1) == 0);  // a destroyed surface is not paced
  CHECK(manager.host_native_window(layer) == 0 && !state->children[1]->opened);
  CHECK(manager.width(layer) == -EINVAL);
  auto replacement = manager.from_surface(200);
  CHECK(replacement && replacement != layer);
  manager.release(replacement);
  CHECK(manager.present_pixels(primary, 0, 0, 1, 1, nullptr) == -ENOTSUP);
  manager.release(primary);
  CHECK(manager.surface_handle(0x7200010000) == primary);
  manager.release(primary);
  CHECK(manager.surface_handle(0x7200010000) == 0);
  manager.close_host_window();
  CHECK(!state->opened && !manager.ready() && !manager.host_native_window());
  // Guest handles can remain live after close; replacing their backend
  // would change the meaning of existing EGL surfaces.
  CHECK(!manager.install_window_backend(
      frost::make_sdl_android_window_backend()));
  // A new surface has no requested format (Surface's mReqFormat is 0): it starts at the default whatever the window
  // itself was given, and format 0 gives the window the default again.
  {
    frost::AndroidSurfaceManager formats(std::make_unique<TestBackend>(std::make_shared<State>()));
    CHECK(formats.open_host_window());
    CHECK(formats.from_surface() != 0);
    CHECK(formats.native_window_geometry(0, 0, 0, 2) == 0 && formats.format() == 2);
    const auto fresh = formats.from_surface(10);
    CHECK(fresh != 0 && formats.format(fresh) == 1);
    CHECK(formats.native_window_geometry(0, 0, 0, 0) == 0 && formats.format() == 1);
  }
  // An independent adapter context owns its plugin and closes on teardown.
  auto independent = std::make_shared<State>();
  {
    frost::AndroidSurfaceManager local(std::make_unique<TestBackend>(independent));
    CHECK(local.open_host_window());
    CHECK(local.width() == 800 && manager.width() == 320);
    CHECK(local.from_surface() != 0);
    // A pad already connected when the app starts is taken into its first device list; other events stay queued.
    frost::AndroidWindowEvent pointer{}, connection{};
    pointer.type = BIFROST_WINDOW_POINTER;
    pointer.action = 0;
    connection.type = BIFROST_WINDOW_GAMEPAD;
    frost::AndroidWindowGamepad pad{};
    pad.kind = BIFROST_GAMEPAD_ADDED;
    pad.device = 7;
    std::snprintf(pad.name, sizeof(pad.name), "pad");
    independent->pads.push_back(pad);
    independent->events = {pointer, connection};
    uint64_t taken = 0, queued = 0;
    CHECK(local.take_gamepad_connection(&taken));
    frost::AndroidSurfaceManager::GamepadInfo info;
    char name[BIFROST_WINDOW_TEXT_MAX + 1];
    CHECK(local.event_device(taken, info, name) == 3 && info.controller == 1);
    local.queue_finish_event(local.input_queue_handle(), taken);
    CHECK(!local.take_gamepad_connection(&taken));
    CHECK(local.queue_get_event(local.input_queue_handle(), &queued, true) == 0);
    CHECK(local.event_type(queued) != frost::AndroidSurfaceManager::EVENT_TYPE_DEVICE);
    local.queue_finish_event(local.input_queue_handle(), queued);
    // RGBA_8888 rows from a producer such as Vulkan, which may leave alpha zero: a translucent layer keeps it, an
    // opaque one (a SurfaceView without an alpha format) must still show the picture.
    auto layer = local.from_surface(300);
    CHECK(layer != 0 && independent->children.size() == 1);
    const uint8_t rows[12] = {0x11, 0x22, 0x33, 0x00, 0x44, 0x55, 0x66, 0x80, 0xEE, 0xEE, 0xEE, 0xEE};
    auto &presented = independent->children.back()->presented;
    CHECK(local.present_rgba(layer, 0, 0, 2, 1, rows, 12) == 0);
    CHECK(presented == std::vector<uint32_t>({0x00112233u, 0x80445566u}));
    CHECK(local.set_surface_opaque(layer, true) == 0);
    CHECK(local.present_rgba(layer, 0, 0, 2, 1, rows, 12) == 0);
    CHECK(presented == std::vector<uint32_t>({0xFF112233u, 0xFF445566u}));
    CHECK(local.present_rgba(layer, 0, 0, 2, 1, rows, 10) == -EINVAL && local.present_rgba(layer, 0, 0, 2, 1, rows, 4) == -EINVAL);
    // The wide loop and its tail give what the plain one does, and write nothing past the row.
    uint32_t in[27], plain[27], wide[27];
    for (uint32_t i = 0; i < 27; ++i) in[i] = i * 2654435761u;
    for (size_t n : {0, 7, 8, 9, 26})
      for (uint32_t alpha : {0u, 0xFF000000u}) {
        std::fill_n(plain, 27, 1u); std::fill_n(wide, 27, 1u);
        frost::rgba_row_scalar(plain, in, n, alpha);
        frost::rgba_row(wide, in, n, alpha);
        CHECK(std::equal(plain, plain + 27, wide));
      }
  }
  CHECK(!independent->opened);
  // The overlay on a 1280x720 window: a translucent panel near the top-left corner, redrawn once per update.
  auto hd = std::make_shared<State>();
  {
    frost::AndroidSurfaceManager local(std::make_unique<TestBackend>(hd));
    CHECK(local.set_buffers_geometry(1280, 720, 1) == 0);
    CHECK(local.open_host_window());
    auto surface = local.from_surface(400);
    local.register_egl_surface(902, surface);
    CHECK(local.present_egl_surface(902));
    local.pump_host_events(nullptr);
    CHECK(hd->width == 1280 && hd->height == 720);
    CHECK(hd->popup_ids.size() == 1 && hd->popup_ids[0] == 0xFFFF0001u);
    CHECK(hd->popup_x > 0 && hd->popup_x == hd->popup_y);
    CHECK(hd->popup_w > 200 && hd->popup_h > 100 && hd->popup_w < hd->width / 2 && hd->popup_h < hd->height / 2);
    CHECK(hd->popup_translucent);
    local.pump_host_events(nullptr);
    CHECK(hd->popup_ids.size() == 1);
    local.destroy_egl_surface(902);
  }
  // A backend without popup layers is asked once, and the title statistics carry on.
  auto no_popups = std::make_shared<State>();
  no_popups->popups_unsupported = true;
  {
    frost::AndroidSurfaceManager local(std::make_unique<TestBackend>(no_popups));
    CHECK(local.open_host_window());
    auto surface = local.from_surface(300);
    local.register_egl_surface(901, surface);
    CHECK(local.present_egl_surface(901));
    local.pump_host_events(nullptr);
    CHECK(no_popups->title.find("OpenGL ES") != std::string::npos && no_popups->popup_ids.empty());
    local.destroy_egl_surface(901);
  }
  // On a scaled host display the window opens at its desktop size and the
  // Android display adopts the native pixel buffer and its density.
  auto scaled = std::make_shared<State>();
  scaled->pixel_density = 1.5;
  {
    frost::AndroidSurfaceManager local(std::make_unique<TestBackend>(scaled));
    CHECK(local.set_buffers_geometry(1280, 720, 1) == 0);
    CHECK(local.open_host_window());
    CHECK(scaled->open_width == 1280 && scaled->open_height == 720);
    CHECK(local.width() == 1920 && local.height() == 1080 && local.density_dpi() == 240);
    CHECK(scaled->width == 1920 && scaled->height == 1080 && !scaled->host_resize);
  }
  CHECK(manager.density_dpi() == 160);
  // The display clock follows the display the window opens on, up to 240 Hz, and paces presents on that grid; the
  // Frame rate setting (BIFROST_ANDROID_REFRESH) fixes it instead. A faster display runs at a whole divisor, an
  // unknown or implausible rate at 60 Hz.
  {
    namespace refresh = frost::display_refresh;
    CHECK(refresh::period_ns(165.0, 0) == std::llround(1e9 / 165.0) && refresh::period_ns(240.0, 0) == std::llround(1e9 / 240.0));
    CHECK(refresh::period_ns(59.94, 0) == std::llround(1e9 / 59.94));
    CHECK(refresh::period_ns(360.0, 0) == std::llround(1e9 / 180.0) && refresh::period_ns(480.0, 0) == std::llround(1e9 / 240.0));
    CHECK(refresh::period_ns(0, 0) == frost::AndroidSurfaceManager::kDefaultVsyncPeriodNs);
    CHECK(refresh::period_ns(NAN, 0) == std::llround(1e9 / 60.0) && refresh::period_ns(20.0, 0) == std::llround(1e9 / 60.0));
    CHECK(refresh::period_ns(165.0, 60) == std::llround(1e9 / 60.0));
    CHECK(refresh::parse("60") == 60 && refresh::parse("240") == 240 && refresh::parse("display") == 0);
    CHECK(refresh::parse("241") == 0 && refresh::parse("29") == 0 && refresh::parse("60hz") == 0 && refresh::parse(nullptr) == 0);
  }
  {
    // Partial popup updates: the changed box, clipped to the layer, and what a buffer missed while another one was
    // shown, the box around every change since it last held the pixels. Guest values cannot overflow the sums.
    using frost::PixelBox;
    const PixelBox box = PixelBox::of(2, 3, 4, 5);
    CHECK(box.x0 == 2 && box.y0 == 3 && box.x1 == 6 && box.y1 == 8 && box.width() == 4 && box.height() == 5);
    CHECK(PixelBox::of(0, 0, -1, 5).empty() && PixelBox{}.empty() && PixelBox{}.width() == 0);
    const PixelBox clipped = PixelBox::of(-5, -5, 10, 10).clipped(3, 4);
    CHECK(clipped.x0 == 0 && clipped.y0 == 0 && clipped.x1 == 3 && clipped.y1 == 4);
    CHECK(PixelBox::of(10, 10, 5, 5).clipped(8, 8).empty());
    CHECK(PixelBox::of(INT64_MAX, INT64_MIN, INT64_MAX, INT64_MAX).clipped(100, 100).empty());
    CHECK(PixelBox::of(INT64_MIN, 0, INT64_MAX, 1).clipped(100, 100).width() == 0);
    // Two buffers take turns. A small one is used again after a bigger frame: it is copied whole, and nothing past its end
    // (this was a write behind the buffer, when the stats overlay grew and shrank).
    PixelBox small, same = PixelBox::of(1, 1, 2, 2);
    small.missed(PixelBox::of(0, 0, 100, 90), 100, 90, 100, 50);
    CHECK(small.x0 == 0 && small.y0 == 0 && small.width() == 100 && small.height() == 50);
    small.missed(PixelBox::of(5, 5, 1, 1), 40, 90, 100, 50);
    CHECK(small.width() == 100 && small.height() == 50);
    same.missed(PixelBox::of(5, 5, 1, 1), 100, 50, 100, 50);
    CHECK(same.x0 == 1 && same.y0 == 1 && same.x1 == 6 && same.y1 == 6);
    PixelBox unused;
    unused.missed(PixelBox::of(0, 0, 9, 9), 9, 9, 0, 0);
    CHECK(unused.empty());
    PixelBox stale;
    stale.unite(PixelBox::of(1, 1, 2, 2));
    stale.unite(PixelBox{});
    stale.unite(PixelBox::of(5, 0, 1, 1));
    CHECK(stale.x0 == 1 && stale.y0 == 0 && stale.x1 == 6 && stale.y1 == 3);
    auto fast = std::make_shared<State>();
    fast->refresh_hz = 165.0;
    for (const char *setting : {static_cast<const char *>(nullptr), "60"}) {
      if (setting) setenv("BIFROST_ANDROID_REFRESH", setting, 1); else unsetenv("BIFROST_ANDROID_REFRESH");
      frost::AndroidSurfaceManager local(std::make_unique<TestBackend>(fast));
      CHECK(local.vsync_period_ns() == frost::AndroidSurfaceManager::kDefaultVsyncPeriodNs);  // before the window
      CHECK(local.set_buffers_geometry(1280, 720, 1) == 0 && local.open_host_window());
      const int64_t expected = std::llround(1e9 / (setting ? 60.0 : 165.0));
      CHECK(local.vsync_period_ns() == expected);
      const auto surface = local.from_surface(500);
      local.register_egl_surface(902, surface);
      (void)local.present_deadline(902, 1);
      const int64_t first = local.present_deadline(902, 1), second = local.present_deadline(902, 1);
      CHECK(first > 0 && first % expected == 0 && second == first + expected);
      local.destroy_egl_surface(902);
      local.release(surface);
    }
    unsetenv("BIFROST_ANDROID_REFRESH");
  }
  // The configured back key ([android] back_key) arrives as KEYCODE_BACK;
  // other keys keep their codes and "none" disables the mapping.
  CHECK(frost::android_keycode_for_name("Escape") == 111);
  CHECK(frost::android_keycode_for_name("f12") == 142);
  CHECK(frost::android_keycode_for_name("a") == 29 && frost::android_keycode_for_name("0") == 7);
  CHECK(frost::android_keycode_for_name("none") == 0);
  CHECK(frost::android_keycode_for_name("f13") == -1 && frost::android_keycode_for_name("esc") == -1);
  auto keys = std::make_shared<State>();
  {
    frost::AndroidSurfaceManager local(std::make_unique<TestBackend>(keys));
    auto key = [&](int code) {
      frost::AndroidWindowEvent event{};
      event.type = BIFROST_WINDOW_KEY;
      event.key_code = code;
      keys->events.push_back(event);
    };
    auto next = [&]() {
      uint64_t handle = 0;
      if (local.queue_get_event(frost::AndroidSurfaceManager::kQueueBase | 1, &handle) != 0) return -1;
      int code = local.key_code(handle);
      local.queue_finish_event(frost::AndroidSurfaceManager::kQueueBase | 1, handle);
      return code;
    };
    frost::set_android_back_key(frost::android_keycode_for_name("escape"));
    key(111); key(29);
    local.pump_host_events(nullptr);
    CHECK(next() == 4 && next() == 29);
    frost::set_android_back_key(0);
    key(111);
    local.pump_host_events(nullptr);
    CHECK(next() == 111 && next() == -1);
  }
  // A mouse wheel reaches apps as a generic motion event: ACTION_SCROLL of SOURCE_MOUSE at the cursor, with its axes.
  auto wheel = std::make_shared<State>();
  {
    frost::AndroidSurfaceManager local(std::make_unique<TestBackend>(wheel));
    CHECK(local.open_host_window());
    const uint64_t queue = frost::AndroidSurfaceManager::kQueueBase | 1;
    frost::AndroidWindowEvent scroll{};
    scroll.type = BIFROST_WINDOW_SCROLL;
    scroll.time_ms = 1234;
    scroll.x = 111; scroll.y = 222;
    scroll.scroll_x = -1.5f; scroll.scroll_y = 2.0f;
    wheel->events.push_back(scroll);
    local.pump_host_events(nullptr);
    uint64_t handle = 0;
    CHECK(local.queue_get_event(queue, &handle, true) == 0);
    CHECK(local.event_type(handle) == 2 && local.event_source(handle) == 0x2002);
    CHECK(local.motion_action(handle) == 8 && local.motion_pointer_count(handle) == 1 && local.motion_pointer_id(handle, 0) == 0);
    CHECK(local.motion_x(handle, 0) == 111 && local.motion_y(handle, 0) == 222);
    CHECK(local.motion_axis_value(handle, 10, 0) == -1.5f && local.motion_axis_value(handle, 9, 0) == 2.0f);
    CHECK(local.motion_down_time(handle) == 1234000000 && local.motion_event_time(handle) == 1234000000);
    local.queue_finish_event(queue, handle);
  }
  // The desktop clipboard: new text reaches the app once, its copies reach the desktop, and its clear takes back only
  // what it put there itself.
  auto clip = std::make_shared<State>();
  {
    frost::AndroidSurfaceManager local(std::make_unique<TestBackend>(clip));
    CHECK(local.open_host_window());
    const uint64_t queue = frost::AndroidSurfaceManager::kQueueBase | 1;
    std::string text;
    auto offer = [&](const char *value) {
      clip->desktop = value;
      clip->desktop_changed = true;
      local.pump_host_events(nullptr);
    };
    offer("from desktop");
    uint64_t handle = 0;
    CHECK(local.queue_get_event(queue, &handle, true) == 0);
    CHECK(local.event_type(handle) == frost::AndroidSurfaceManager::EVENT_TYPE_CLIPBOARD);
    local.queue_finish_event(queue, handle);
    CHECK(local.take_clipboard(text) == 1 && text == "from desktop" && local.take_clipboard(text) == 0);
    offer("from desktop");  // offered again as the window regains focus: nothing new
    CHECK(local.queue_get_event(queue, &handle, true) == -11 && local.take_clipboard(text) == 0);
    CHECK(local.share_clipboard("from app") == 0);
    local.pump_host_events(nullptr);
    CHECK(clip->copies.size() == 1 && clip->desktop == "from app");
    offer("from app");  // the app's own text coming back
    CHECK(local.take_clipboard(text) == 0);
    CHECK(local.share_clipboard("") == 0);
    local.pump_host_events(nullptr);
    CHECK(clip->copies.size() == 2 && clip->desktop.empty());
    offer("a password");
    CHECK(local.queue_get_event(queue, &handle) == -11);  // a native input queue never sees clipboard events
    CHECK(local.share_clipboard("") == 0);                // a clear never takes back another program's text
    local.pump_host_events(nullptr);
    CHECK(clip->copies.size() == 2 && clip->desktop == "a password");
    clip->copy_result = -EACCES;  // no focus: the copy is dropped, never placed later over something newer
    CHECK(local.share_clipboard("late") == 0);
    local.pump_host_events(nullptr);
    clip->copy_result = 0;
    local.pump_host_events(nullptr);
    CHECK(clip->copies.size() == 2);
    CHECK(local.share_clipboard(std::string("a\0b", 3)) == -EINVAL);
    CHECK(local.share_clipboard(std::string(BIFROST_WINDOW_CLIPBOARD_MAX + 1, 'x')) == -EINVAL);
  }
  // Its picture: announced without being read, read by any thread through the window thread, only ever a whole PNG.
  auto gallery = std::make_shared<State>();
  {
    frost::AndroidSurfaceManager local(std::make_unique<TestBackend>(gallery));
    CHECK(local.open_host_window());
    const uint64_t queue = frost::AndroidSurfaceManager::kQueueBase | 1;
    const std::string end("\0\0\0\0IEND\xae\x42\x60\x82", 12), png = "\x89PNG\r\n\x1a\n" + std::string(300, 'p') + end;
    std::string read;
    uint64_t handle = 0;
    gallery->picture = png;
    gallery->picture_changed = true;
    local.pump_host_events(nullptr);
    CHECK(local.queue_get_event(queue, &handle, true) == 0 && local.motion_action(handle) == 1);
    CHECK(local.event_type(handle) == frost::AndroidSurfaceManager::EVENT_TYPE_CLIPBOARD);
    local.queue_finish_event(queue, handle);
    CHECK(gallery->picture_reads == 0 && local.take_clipboard(read) == 0);
    CHECK(local.read_clipboard_image(read) == 0 && read == png);  // the window thread itself
    std::atomic<int> result{1};
    std::string other;
    std::thread app([&] { result = local.read_clipboard_image(other); });
    while (result == 1) { local.pump_host_events(nullptr); std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
    app.join();
    CHECK(result == 0 && other == png && gallery->picture_reads == 2);
    gallery->picture.resize(png.size() - 4);  // the owner was too slow to write it all
    CHECK(local.read_clipboard_image(read) == -EIO && read.empty());
    gallery->read_result = -ENOENT;
    CHECK(local.read_clipboard_image(read) == -ENOENT);
    CHECK(local.share_clipboard_image("not a picture") == -EINVAL && local.share_clipboard_image(png.substr(0, 100)) == -EINVAL);
    CHECK(local.share_clipboard_image(png) == 0);
    local.pump_host_events(nullptr);
    CHECK(gallery->picture == png && gallery->copies.empty());
    CHECK(local.share_clipboard_image(png) == 0 && local.share_clipboard("newer text") == 0);  // the newest copy wins
    local.pump_host_events(nullptr);
    CHECK(gallery->copies.size() == 1 && gallery->desktop == "newer text" && gallery->picture.empty());
    CHECK(local.share_clipboard_image(png) == 0);
    local.pump_host_events(nullptr);
    CHECK(local.share_clipboard("") == 0);  // a clear takes the app's picture back
    local.pump_host_events(nullptr);
    CHECK(gallery->copies.size() == 2 && gallery->picture.empty());
  }
  setenv("BIFROST_ANDROID_CLIPBOARD", "0", 1);
  auto unshared = std::make_shared<State>();
  {
    frost::AndroidSurfaceManager local(std::make_unique<TestBackend>(unshared));
    CHECK(local.open_host_window());
    unshared->desktop = "kept on the desktop";
    unshared->desktop_changed = true;
    local.pump_host_events(nullptr);
    std::string text;
    CHECK(local.take_clipboard(text) == -EPERM && local.share_clipboard("from app") == -EPERM);
    CHECK(local.read_clipboard_image(text) == -EPERM && local.share_clipboard_image(text) == -EPERM);
    CHECK(unshared->desktop_changed && unshared->copies.empty());  // the host never read or wrote it
  }
  unsetenv("BIFROST_ANDROID_CLIPBOARD");
  std::puts("android_window_backend_host: checks passed");
}
