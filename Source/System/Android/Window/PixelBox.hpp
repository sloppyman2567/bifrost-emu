#pragma once
// A rectangle of a pixel layer, for partial updates: the part of a framework popup that changed since its last show,
// and the part each of a layer's buffers missed while another one was on screen. SDL- and Wayland-free, so
// `make test-android-window-backend` covers it.
#include <algorithm>
#include <cstdint>

namespace frost {
struct PixelBox {
  int32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;  // [x0, x1) x [y0, y1)

  // x, y, width, height as the guest passes them, any 64-bit values: each is clamped to 32 bits before the sum, and a
  // negative size gives an empty box.
  static PixelBox of(int64_t x, int64_t y, int64_t w, int64_t h) {
    auto clamp = [](int64_t v) { return std::clamp<int64_t>(v, INT32_MIN, INT32_MAX); };
    const int64_t cx = clamp(x), cy = clamp(y);
    const int64_t cw = std::clamp<int64_t>(w, 0, INT32_MAX), ch = std::clamp<int64_t>(h, 0, INT32_MAX);
    return {int32_t(cx), int32_t(cy), int32_t(clamp(cx + cw)), int32_t(clamp(cy + ch))};
  }
  bool empty() const { return x0 >= x1 || y0 >= y1; }
  int32_t width() const { return empty() ? 0 : int32_t(std::min<int64_t>(int64_t(x1) - x0, INT32_MAX)); }
  int32_t height() const { return empty() ? 0 : int32_t(std::min<int64_t>(int64_t(y1) - y0, INT32_MAX)); }
  // The smallest box holding both.
  void unite(const PixelBox &other) {
    if (other.empty()) return;
    if (empty()) { *this = other; return; }
    x0 = std::min(x0, other.x0); y0 = std::min(y0, other.y0);
    x1 = std::max(x1, other.x1); y1 = std::max(y1, other.y1);
  }
  // Inside a w x h layer; empty when nothing of it is.
  PixelBox clipped(int32_t w, int32_t h) const {
    PixelBox box{std::max(x0, 0), std::max(y0, 0), std::min(x1, w), std::min(y1, h)};
    return box.empty() ? PixelBox{} : box;
  }
  // As what a w x h buffer lacks: `change` of a frame_w x frame_h frame was shown from another buffer. All of it when the frame has
  // another size, never a part outside this buffer.
  void missed(const PixelBox &change, int32_t frame_w, int32_t frame_h, int32_t w, int32_t h) {
    if (frame_w == w && frame_h == h) unite(change);
    else *this = of(0, 0, w, h);
  }
};
}  // namespace frost
