#pragma once
// What an app's window shows until the app has drawn: its icon on a plain dark colour, as Android's starting window. Asgard makes the
// file (android_desktop.start_picture) and names it in BIFROST_ANDROID_START_PICTURE. It is painted below every layer, so
// whatever the app draws covers it.
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>
namespace frost {
class StartPicture {
public:
  // "BSP1", the icon's side and the background as 0xRRGGBB, then the icon's rows as premultiplied 0xAARRGGBB, all little-endian.
  static std::unique_ptr<StartPicture> load(const char *path) {
    if (!path || !*path) return {};
    std::unique_ptr<std::FILE, int (*)(std::FILE *)> file(std::fopen(path, "rbe"), std::fclose);
    uint32_t head[3];
    if (!file || std::fread(head, sizeof head, 1, file.get()) != 1 || std::memcmp(head, "BSP1", 4) || !head[1] || head[1] > 1024) return {};
    auto picture = std::make_unique<StartPicture>();
    picture->side_ = int32_t(head[1]);
    picture->background_ = head[2] & 0xFFFFFF;
    picture->icon_.resize(size_t(head[1]) * head[1]);
    if (std::fread(picture->icon_.data(), 4, picture->icon_.size(), file.get()) != picture->icon_.size()) return {};
    return picture;
  }
  // Opaque 0xFFRRGGBB words, w to a row. The icon takes a third of the shorter side, in the middle, and is never enlarged.
  void paint(uint32_t *out, int32_t w, int32_t h) const {
    std::fill_n(out, size_t(w) * size_t(h), 0xFF000000u | background_);
    const int32_t side = std::min(side_, std::min(w, h) * 34 / 100), left = (w - side) / 2, top = (h - side) / 2;
    for (int32_t y = 0; y < side; ++y)
      for (int32_t x = 0; x < side; ++x) out[size_t(top + y) * size_t(w) + size_t(left + x)] = blended(x, y, side);
  }
private:
  // The mean of the icon's pixels under one of the shown icon's, over the background.
  uint32_t blended(int32_t x, int32_t y, int32_t side) const {
    const int32_t x0 = int32_t(int64_t(x) * side_ / side), x1 = std::max(x0 + 1, int32_t(int64_t(x + 1) * side_ / side));
    const int32_t y0 = int32_t(int64_t(y) * side_ / side), y1 = std::max(y0 + 1, int32_t(int64_t(y + 1) * side_ / side));
    uint32_t sum[4] = {};
    for (int32_t sy = y0; sy < y1; ++sy)
      for (int32_t sx = x0; sx < x1; ++sx)
        for (int c = 0; c < 4; ++c) sum[c] += icon_[size_t(sy) * size_t(side_) + size_t(sx)] >> (8 * c) & 255;
    const uint32_t count = uint32_t((x1 - x0) * (y1 - y0)), alpha = (sum[3] + count / 2) / count;
    uint32_t pixel = 0xFF000000u;
    for (int c = 0; c < 3; ++c)
      pixel |= std::min(255u, (sum[c] + count / 2) / count + ((background_ >> (8 * c) & 255) * (255 - alpha) + 127) / 255) << (8 * c);
    return pixel;
  }
  int32_t side_ = 0;
  uint32_t background_ = 0;
  std::vector<uint32_t> icon_;
};
// The app has shown a picture of its own, in this process's only window. Any thread; the window thread reads it.
inline std::atomic<bool> g_app_drew{false};
inline void note_app_drew() { if (!g_app_drew.load(std::memory_order_relaxed)) g_app_drew.store(true, std::memory_order_relaxed); }
}  // namespace frost
