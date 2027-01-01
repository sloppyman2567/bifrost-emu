#include "System/Android/Window/WheelGestures.hpp"
#include <algorithm>
#include <cmath>

namespace frost {
namespace {
// Finger spacing limits, as fractions of the surface's smaller side.
constexpr float kMinSpacing = 0.06f, kMaxSpacing = 0.42f;
constexpr float kEdge = 8.0f;  // pixels kept between the fingers and the surface edge
// The wheel's one-finger drag: 60 px at 720p for each notch. Every 8 ms the finger goes a fifth of the way
// that is left, within the limits below (fractions of the smaller side), so a notch eases out over about a tenth of a second and
// several run into one glide.
constexpr float kSwipePixelsAt720 = 60.0f;
constexpr float kSwipeEase = 0.2f, kSwipeSlowest = 1.0f / 360, kSwipeFastest = 0.08f;
constexpr float kSwipeStart = 0.25f;  // notches a trackpad adds up to before the finger goes down
constexpr float kSwipeTap = 0.05f;    // too short a way to go down again for: the app would take it for a tap
constexpr float kSwipeDrift = 0.1f;   // how far the pointer may drift before the next notch takes hold where it is now
// The finger stays down between the notches of a slowly turned wheel: each lift would be a press of its own to the app. It is
// short of a long press. kSwipeRegripMs is the gap before it goes down again elsewhere, so the app sees two touches.
constexpr uint64_t kSwipeStepMs = 8, kSwipeIdleMs = 350, kSwipeRegripMs = 24;
// How much of the surface is free ahead of the finger when it takes hold: at most half for the first hold, which should stay near
// the pointer. A scroll that ran into the edge gets more, as each hold is another press to the app; not all of it, as the bars
// at the surface's edges are seldom part of the list.
constexpr float kSwipeFirstRoom = 0.5f, kSwipeRegripRoom = 0.77f;
constexpr int32_t kDown = 0, kUp = 1, kMove = 2;
}  // namespace

void WheelGestures::set_view(int32_t width, int32_t height) {
    width_ = width;
    height_ = height;
}

float WheelGestures::extent() const {
    const int32_t side = std::min(width_, height_);
    return side > 0 ? static_cast<float>(side) : 720.0f;
}

float WheelGestures::scroll_step() const { return std::max(24.0f, 0.05f * extent()); }

void WheelGestures::emit(int32_t finger, int32_t action, float x, float y, uint64_t now_ms,
                         std::vector<WheelEvent>& out) const {
    WheelEvent event{};
    event.type = BIFROST_WINDOW_POINTER;
    event.action = action;
    event.pointer_id = finger;
    event.x = x;
    event.y = y;
    event.pressure = action == kUp ? 0.0f : 1.0f;
    event.time_ms = static_cast<int64_t>(now_ms);
    out.push_back(event);
}

// Keep both fingers, at their widest spacing, on the surface.
void WheelGestures::clamp_center(float& x, float& y) const {
    const float half = kMaxSpacing * extent() / 2 + kEdge;
    const float width = static_cast<float>(width_ > 0 ? width_ : 1), height = static_cast<float>(height_ > 0 ? height_ : 1);
    x = width > 2 * half ? std::clamp(x, half, width - half) : width / 2;
    y = height > 2 * kEdge ? std::clamp(y, kEdge, height - kEdge) : height / 2;
}

void WheelGestures::begin(Mode mode, float x, float y, uint64_t now_ms, std::vector<WheelEvent>& out) {
    x_ = x;
    y_ = y;
    clamp_center(x_, y_);
    spacing_ = base_spacing();
    mode_ = mode;
    last_ms_ = now_ms;
    emit(kFirstFinger, kDown, x_ - spacing_ / 2, y_, now_ms, out);
    emit(kSecondFinger, kDown, x_ + spacing_ / 2, y_, now_ms, out);
}

void WheelGestures::place(float x, float y, float spacing, uint64_t now_ms, std::vector<WheelEvent>& out) {
    if (x == x_ && y == y_ && spacing == spacing_) return;
    x_ = x;
    y_ = y;
    spacing_ = spacing;
    emit(kFirstFinger, kMove, x_ - spacing_ / 2, y_, now_ms, out);
    emit(kSecondFinger, kMove, x_ + spacing_ / 2, y_, now_ms, out);
}

void WheelGestures::end(uint64_t now_ms, std::vector<WheelEvent>& out) {
    if (mode_ == Mode::None) return;
    if (mode_ == Mode::Swipe) {
        swipe_lift(now_ms, out);
        swipe_left_x_ = swipe_left_y_ = 0;
    } else {
        emit(kSecondFinger, kUp, x_ + spacing_ / 2, y_, now_ms, out);
        emit(kFirstFinger, kUp, x_ - spacing_ / 2, y_, now_ms, out);
    }
    mode_ = Mode::None;
}

void WheelGestures::zoom(double factor, float x, float y, uint64_t now_ms, std::vector<WheelEvent>& out) {
    if (!(factor > 0) || !std::isfinite(factor)) return;
    if (mode_ != Mode::Zoom) {
        end(now_ms, out);
        begin(Mode::Zoom, x, y, now_ms, out);
    }
    last_ms_ = now_ms;
    const float low = kMinSpacing * extent(), high = kMaxSpacing * extent();
    float wanted = spacing_ * static_cast<float>(factor);
    const float bounded = std::clamp(wanted, low, high);
    if (bounded != wanted) {
        // Out of room: take what is left, then lift and start again so the zoom carries on.
        place(x_, y_, bounded, now_ms, out);
        const float remaining = wanted / bounded;
        const float cx = x_, cy = y_;
        end(now_ms, out);
        begin(Mode::Zoom, cx, cy, now_ms, out);
        wanted = std::clamp(spacing_ * remaining, low, high);
    }
    place(x_, y_, wanted, now_ms, out);
}

void WheelGestures::pan(float dx, float dy, float x, float y, uint64_t now_ms, std::vector<WheelEvent>& out) {
    if (mode_ != Mode::Pan) {
        end(now_ms, out);
        begin(Mode::Pan, x, y, now_ms, out);
    }
    last_ms_ = now_ms;
    float nx = x_ + dx, ny = y_ + dy;
    float bx = nx, by = ny;
    clamp_center(bx, by);
    if (bx != nx || by != ny) {
        // Out of room: go as far as the surface allows, then lift and start again at the cursor.
        place(bx, by, spacing_, now_ms, out);
        end(now_ms, out);
        begin(Mode::Pan, x, y, now_ms, out);
        nx = x_ + dx;
        ny = y_ + dy;
        clamp_center(nx, ny);
    } else {
        nx = bx;
        ny = by;
    }
    place(nx, ny, spacing_, now_ms, out);
}

// Put the finger down at the cursor, moved back from the way it is going when the surface's edge is closer than `room`.
void WheelGestures::swipe_grip(float room, uint64_t now_ms, std::vector<WheelEvent>& out) {
    const auto start = [&](float at, float left, int32_t size) {
        if (size <= 2 * kEdge) return at;
        const float low = kEdge, high = static_cast<float>(size) - kEdge, back = std::min(room, (high - low) * (swipe_ran_out_ ? kSwipeRegripRoom : kSwipeFirstRoom));
        return left > 0 ? std::clamp(at, low, high - back) : left < 0 ? std::clamp(at, low + back, high) : at;
    };
    x_ = start(swipe_at_x_, swipe_left_x_, width_);
    y_ = start(swipe_at_y_, swipe_left_y_, height_);
    swipe_down_ = true;
    swipe_ran_out_ = false;
    emit(kFirstFinger, kDown, x_, y_, now_ms, out);
}

void WheelGestures::swipe_lift(uint64_t now_ms, std::vector<WheelEvent>& out) {
    if (swipe_down_) emit(kFirstFinger, kUp, x_, y_, now_ms, out);
    swipe_down_ = false;
}

void WheelGestures::swipe(float dx, float dy, float x, float y, uint64_t now_ms, std::vector<WheelEvent>& out) {
    if (!std::isfinite(dx) || !std::isfinite(dy) || (dx == 0 && dy == 0)) return;
    // The wheel's own axis; right drags the finger left.
    const bool vertical = std::fabs(dy) >= std::fabs(dx);
    float notches = vertical ? dy : -dx;
    const bool begins = mode_ != Mode::Swipe;
    if (begins) {
        notches = swipe_start_ += notches;
        if (std::fabs(notches) < kSwipeStart) return;
        end(now_ms, out);
        mode_ = Mode::Swipe;
        swipe_ran_out_ = false;
        spacing_ = 0;
        swipe_next_step_ms_ = 0;
    }
    swipe_start_ = 0;
    last_ms_ = now_ms;
    const float drift = kSwipeDrift * extent();
    if (swipe_down_ && (std::fabs(x - swipe_at_x_) > drift || std::fabs(y - swipe_at_y_) > drift)) {
        swipe_lift(now_ms, out);
        swipe_ran_out_ = false;
        swipe_left_x_ = swipe_left_y_ = 0;
        swipe_next_step_ms_ = now_ms + kSwipeRegripMs;
    } else if (swipe_left_x_ == 0 && swipe_left_y_ == 0) {
        swipe_next_step_ms_ = std::max(swipe_next_step_ms_, now_ms + kSwipeStepMs);
    }
    if (!swipe_down_) { swipe_at_x_ = x; swipe_at_y_ = y; }
    float &left = vertical ? swipe_left_y_ : swipe_left_x_, &other = vertical ? swipe_left_x_ : swipe_left_y_;
    other = 0;
    if (left * notches < 0) left = 0;  // turned back
    left += notches * std::max(15.0f, kSwipePixelsAt720 * extent() / 720.0f);
    if (begins) swipe_grip(std::fabs(left), now_ms, out);
}

// One step of the glide, at the time it was due.
void WheelGestures::swipe_step(uint64_t due_ms, std::vector<WheelEvent>& out) {
    swipe_next_step_ms_ = due_ms + kSwipeStepMs;
    if (!swipe_down_) return swipe_grip(swipe_ran_out_ ? static_cast<float>(std::max(width_, height_)) : extent() / 2, due_ms, out);
    const bool vertical = swipe_left_y_ != 0;
    float &left = vertical ? swipe_left_y_ : swipe_left_x_, &at = vertical ? y_ : x_;
    const float way = std::fabs(left), step = std::clamp(way * kSwipeEase, kSwipeSlowest * extent(), kSwipeFastest * extent());
    const float wanted = at + std::copysign(std::min(step, way), left);
    const int32_t size = vertical ? height_ : width_;
    const float next = size > 2 * kEdge ? std::clamp(wanted, std::min(at, kEdge), std::max(at, static_cast<float>(size) - kEdge)) : wanted;
    left = way <= step && next == wanted ? 0 : left - (next - at);
    if (next != at) {
        at = next;
        emit(kFirstFinger, kMove, x_, y_, due_ms, out);
    }
    if (next != wanted) {  // out of room: take hold again
        swipe_lift(due_ms, out);
        swipe_ran_out_ = true;
        if (std::fabs(left) < kSwipeTap * extent()) left = 0;
        swipe_next_step_ms_ = due_ms + kSwipeRegripMs;
    }
}

void WheelGestures::drag_begin(float x, float y, uint64_t now_ms, std::vector<WheelEvent>& out) {
    end(now_ms, out);
    begin(Mode::Drag, x, y, now_ms, out);
}

void WheelGestures::drag_move(float x, float y, uint64_t now_ms, std::vector<WheelEvent>& out) {
    if (mode_ != Mode::Drag) return;
    clamp_center(x, y);
    place(x, y, spacing_, now_ms, out);
}

void WheelGestures::drag_end(uint64_t now_ms, std::vector<WheelEvent>& out) {
    if (mode_ == Mode::Drag) end(now_ms, out);
}

void WheelGestures::idle(uint64_t now_ms, std::vector<WheelEvent>& out) {
    if ((mode_ == Mode::Zoom || mode_ == Mode::Pan) && now_ms >= last_ms_ && now_ms - last_ms_ >= kIdleMs)
        end(now_ms, out);
}

void WheelGestures::tick(uint64_t now_ms, std::vector<WheelEvent>& out) {
    idle(now_ms, out);
    if (mode_ != Mode::Swipe) return;
    while ((swipe_left_x_ != 0 || swipe_left_y_ != 0) && now_ms >= swipe_next_step_ms_) swipe_step(swipe_next_step_ms_, out);
    if (swipe_left_x_ == 0 && swipe_left_y_ == 0 && now_ms >= last_ms_ + kSwipeIdleMs && now_ms >= swipe_next_step_ms_)
        end(now_ms, out);
}

void WheelGestures::cancel(uint64_t now_ms, std::vector<WheelEvent>& out) { end(now_ms, out); }
}  // namespace frost
