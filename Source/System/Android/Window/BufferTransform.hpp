#pragma once
#include <cstdint>
namespace frost {
// The wl_surface.set_buffer_transform value that shows a buffer the way SurfaceFlinger shows it with an Android buffer
// transform (NATIVE_WINDOW_TRANSFORM_* bits: 1 FLIP_H, 2 FLIP_V, 4 ROT_90; INVERSE_DISPLAY and above are ignored).
//
// SurfaceFlinger (libs/ui Transform::set) applies R*(H*V) to the buffer: flip vertically, flip horizontally, then
// rotate 90 degrees clockwise, in y-down screen coordinates. Wayland's buffer transform says how the client already
// transformed the buffer, and the compositor shows it with the inverse; its values are a flip around the vertical axis
// followed by a counter-clockwise rotation (wl_output.transform: normal, 90, 180, 270, flipped, flipped_90, ...). So
// the result is the Wayland value whose matrix is the inverse of SurfaceFlinger's.
struct Mat2 { int a, b, c, d; };  // [a b; c d] acting on column vectors (x, y)
constexpr Mat2 mul(Mat2 l, Mat2 r) {
  return {l.a * r.a + l.b * r.c, l.a * r.b + l.b * r.d, l.c * r.a + l.d * r.c, l.c * r.b + l.d * r.d};
}
constexpr bool same(Mat2 l, Mat2 r) { return l.a == r.a && l.b == r.b && l.c == r.c && l.d == r.d; }
constexpr Mat2 kIdentity{1, 0, 0, 1};
constexpr Mat2 kFlipH{-1, 0, 0, 1};      // mirror left and right (around the vertical axis)
constexpr Mat2 kFlipV{1, 0, 0, -1};      // mirror top and bottom
constexpr Mat2 kRotateCw{0, -1, 1, 0};   // (x, y) -> (-y, x): clockwise on a y-down screen
constexpr Mat2 kRotateCcw{0, 1, -1, 0};  // its inverse
constexpr Mat2 android_transform_matrix(uint32_t transform) {
  Mat2 m = kIdentity;
  if (transform & 2) m = mul(kFlipV, m);
  if (transform & 1) m = mul(kFlipH, m);
  if (transform & 4) m = mul(kRotateCw, m);
  return m;
}
constexpr Mat2 wayland_transform_matrix(int transform) {  // what the client applied: flip, then rotate CCW
  Mat2 m = (transform & 4) ? kFlipH : kIdentity;
  for (int i = 0; i < (transform & 3); ++i) m = mul(kRotateCcw, m);
  return m;
}
constexpr int wayland_buffer_transform(uint32_t transform) {
  const Mat2 shown = android_transform_matrix(transform & 7);
  for (int wayland = 0; wayland < 8; ++wayland)
    if (same(mul(wayland_transform_matrix(wayland), shown), kIdentity)) return wayland;
  return 0;
}
// A buffer turned by 90 or 270 degrees shows with its width and height swapped.
constexpr bool buffer_transform_swaps_axes(uint32_t transform) { return (transform & 4) != 0; }
}  // namespace frost
