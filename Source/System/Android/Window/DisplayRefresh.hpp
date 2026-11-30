#pragma once
// The display clock's rate: an Android window's virtual display refreshes as fast as the host display holding it, up
// to 240 Hz, so a game that draws once per vsync runs at that display's frame rate. The Frame rate setting
// (BIFROST_ANDROID_REFRESH) can fix it at a number of hertz instead. SDL-free, so `make test-android-window-backend`
// covers it.
#include <cmath>
#include <cstdint>
#include <cstdlib>

namespace frost {
namespace display_refresh {
constexpr int32_t kMin = 30, kMax = 240;     // hertz; a display or setting outside them gets the fallback
constexpr int32_t kFallback = 60;            // when the host display's rate is unknown
constexpr int64_t kSecondNs = 1000000000LL;

// The setting's value from its environment text: a whole number of hertz from kMin to kMax, or 0 (follow the display)
// for none, "display", text that is not a plain number and a number out of range.
inline int32_t parse(const char *text) {
  if (!text || *text < '0' || *text > '9') return 0;
  char *end = nullptr;
  const long value = std::strtol(text, &end, 10);
  return (*end || value < kMin || value > kMax) ? 0 : int32_t(value);
}

// The clock period in nanoseconds for a display refreshing at `display_hz` (0 or less when unknown) and a setting from
// parse(). A display faster than kMax runs at its largest whole divisor that is not (360 Hz at 180), so each frame still
// lands on a refresh of its own; one slower than kMin, or unknown, runs at kFallback.
inline int64_t period_ns(double display_hz, int32_t setting_hz) {
  double hz = setting_hz > 0 ? setting_hz : display_hz;
  if (!std::isfinite(hz) || hz < kMin) hz = kFallback;
  if (hz > kMax) hz /= std::ceil(hz / kMax);
  return std::llround(kSecondNs / hz);
}
}  // namespace display_refresh
}  // namespace frost
