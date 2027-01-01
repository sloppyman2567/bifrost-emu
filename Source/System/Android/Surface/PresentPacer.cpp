// PresentPacer.cpp — see PresentPacer.hpp.
#include "System/Android/Surface/PresentPacer.hpp"
#include <algorithm>
#include <cmath>
#include <numbers>

namespace frost {
namespace {
// `time` moved by whole periods to where it is closest to 0.
int64_t nearest(int64_t time, int64_t period) {
    const int64_t rest = ((time + period / 2) % period + period) % period;
    return rest - period / 2;
}
}  // namespace

int64_t PresentPacer::tick_slot(int64_t now, int64_t period, int swap_interval, int64_t& last) {
    const int64_t from = now - kSlackNs;
    if (last) {
        const int64_t due = last + static_cast<int64_t>(swap_interval) * period;
        if (due >= from) return last = due;
        last = (now + period - 1) / period * period;  // late: shown at the next tick, sent now
        return now;
    }
    // The first frame takes the first tick at or after now - slack.
    return last = (from + period - 1) / period * period;
}

int64_t PresentPacer::usual_interval() const {
    auto sorted = intervals_;
    std::nth_element(sorted.begin(), sorted.begin() + kFrames / 2, sorted.end());
    return sorted[kFrames / 2];
}

int64_t PresentPacer::ready_point(int64_t period) const {
    // The phases lie on a circle: turn it so that their middle is 0.
    double x = 0, y = 0;
    const double turn = 2 * std::numbers::pi / static_cast<double>(period);
    for (const int64_t phase : phases_) {
        x += std::cos(turn * static_cast<double>(phase));
        y += std::sin(turn * static_cast<double>(phase));
    }
    const auto middle = static_cast<int64_t>(std::atan2(y, x) / turn);
    std::array<int64_t, kFrames> apart;  // the oldest first
    for (size_t i = 0; i < kFrames; ++i) apart[i] = nearest(phases_[(frames_ + i) % kFrames] - middle, period);
    const auto median = [](auto first, auto last) {
        std::nth_element(first, first + (last - first) / 2, last);
        return *(first + (last - first) / 2);
    };
    auto sorted = apart;
    const int64_t moved = median(apart.begin() + kFrames / 2, apart.end()) - median(apart.begin(), apart.begin() + kFrames / 2);
    std::sort(sorted.begin(), sorted.end());
    // A beat is kept more easily than it is found: a few odd frames must not turn the holding off and on.
    const bool found = goal_ >= 0;
    const int64_t most_moved = found ? 2500000 : 1200000, widest = found ? std::min<int64_t>(7000000, period * 2 / 5) : std::min<int64_t>(4000000, period / 4);
    if (std::abs(moved) > most_moved || sorted[kFrames * 3 / 4] - sorted[kFrames / 8] > widest) return -1;
    // All but the latest few are ready by then.
    const int64_t point = middle + std::min(sorted[kFrames - 4], sorted[kFrames / 2] + kLongestHoldNs / 2);
    return (point % period + period) % period;
}

int64_t PresentPacer::slot(int64_t now, int64_t period, int swap_interval) {
    if (period != period_) { *this = {}; period_ = period; }
    const int64_t interval = now - ready_;
    const bool first = !ready_;
    ready_ = now;
    const auto by_ticks = [&] { goal_ = -1; held_ = false; return tick_slot(now, period, swap_interval, last_); };
    if (first) return by_ticks();
    const bool full = frames_ >= kFrames;
    const int64_t usual = full ? usual_interval() : 0;
    // A hold can cost one tick. What takes longer is the game's own, such as loading.
    lost_[frames_ % kHeldFrames] = held_ && full && interval > usual + period * 3 / 4 && interval < usual + period * 3 / 2;
    intervals_[frames_ % kFrames] = interval;
    phases_[frames_ % kFrames] = now % period;
    ++frames_;
    if (std::count(lost_.begin(), lost_.end(), true) >= kLostForGood) {
        pause_ = next_pause_;
        next_pause_ = std::min(2 * next_pause_, kLongestPause);
        lost_ = {};
    }
    if (pause_ > 0) { --pause_; return by_ticks(); }
    if (!full || usual < period * swap_interval * 3 / 2) return by_ticks();
    const int64_t point = ready_point(period);
    if (point < 0) return by_ticks();
    // Moved slowly: a step would be seen.
    goal_ = goal_ < 0 ? point : goal_ + std::clamp<int64_t>(nearest(point - goal_, period), -100000, 100000);
    const int64_t hold = std::clamp<int64_t>(nearest(goal_ - now % period, period), 0, kLongestHoldNs);
    held_ = hold > 0;
    last_ = (now + hold + period - 1) / period * period;
    return now + hold;
}

}  // namespace frost
