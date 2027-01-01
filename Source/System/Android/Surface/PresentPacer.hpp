// PresentPacer.hpp — when a finished frame of one window goes to the screen.
//
// A phone shows frames at its screen's ticks only, so small differences in a game's work never reach the eye. Here a frame could be
// shown at any time, and the pacer stands in for the ticks: multiples of `period` of CLOCK_MONOTONIC, the clock that the app's
// Choreographer runs on too.
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>

namespace frost {

class PresentPacer {
public:
    // A frame this close after its tick still takes it.
    static constexpr int64_t kSlackNs = 1000000;
    // The longest a frame is held to keep a slower game's beat.
    static constexpr int64_t kLongestHoldNs = 8000000;

    // When the frame that is ready at `now` may be shown (CLOCK_MONOTONIC, ns); not after `now`: at once.
    //
    // A game that draws every second tick or less often is never in time for the next one. If its frames have been ready at about
    // the same point between two ticks, it runs on our clock, and they go out at one point a little behind that, so that an early
    // and a late frame look alike. A game that sleeps between its frames moves against the clock and is never held: it would start
    // its next frame that much later and lose speed. Neither is one that misses ticks when it is held.
    int64_t slot(int64_t now, int64_t period, int swap_interval);

    // The rule for all others. A frame in time for its tick (`last` + swap_interval ticks, kSlackNs late at most) waits for it, as
    // SurfaceFlinger shows a buffer at a vsync and an app that swaps faster than the display is held to its rate. One that missed it
    // goes out at once and takes the next tick: queueBuffer never blocks a frame that is behind. `last` is the tick that the frame
    // before took, 0 for none.
    static int64_t tick_slot(int64_t now, int64_t period, int swap_interval, int64_t& last);

private:
    static constexpr size_t kFrames = 32, kHeldFrames = 2 * kFrames;
    static constexpr int kLostForGood = 5;     // of kHeldFrames: held frames after which the next one came a tick or more late
    static constexpr int kLongestPause = 8192;

    // The point after a tick at which most frames are ready, or -1 while they have no common one.
    int64_t ready_point(int64_t period) const;
    int64_t usual_interval() const;

    int64_t last_ = 0, ready_ = 0, period_ = 0;
    int64_t goal_ = -1;  // the point after a tick at which frames go out; -1: no beat
    std::array<int64_t, kFrames> phases_{}, intervals_{};
    std::array<bool, kHeldFrames> lost_{};
    uint64_t frames_ = 0;
    int pause_ = 0, next_pause_ = 256;  // frames without a hold, after one cost the game too much
    bool held_ = false;
};

}  // namespace frost
