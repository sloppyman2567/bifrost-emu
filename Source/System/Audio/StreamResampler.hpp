// StreamResampler.hpp — converts one stream's stereo frames to the output rate, continuously across writes.
//
// A windowed-sinc filter over the last kTaps input frames, tabulated at kPhases positions between two of
// them. The position is kept in whole units of 1/output_rate input frames, so however a stream is sliced
// into writes the output length is exact and the waveform has no seam. The filter reads nothing ahead: the
// output lags the input by kTaps/2 frames, and every accepted frame yields its output at once, so frame
// counters need no flush. Equal rates pass through untouched.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>
namespace arm64emu {
class StreamResampler {
public:
    static constexpr size_t kTaps = 32;
    // Sets the conversion. A changed input rate keeps the history, so the waveform stays continuous.
    void configure(uint32_t input_rate, uint32_t output_rate) {
        if (input_rate == in_ && output_rate == out_) return;
        in_ = input_rate;
        out_ = output_rate;
        position_ = 0;
        if (in_ != out_) build_table();
    }
    // Forgets the audio seen so far, for a stream whose queue was dropped.
    void reset() {
        history_.fill(0);
        position_ = 0;
    }
    // Output frames the next `frames` input frames give.
    size_t output_frames(size_t frames) const {
        if (in_ == out_) return frames;
        const uint64_t end = static_cast<uint64_t>(frames) * out_;
        return end > position_ ? static_cast<size_t>((end - position_ + in_ - 1) / in_) : 0;
    }
    // Most input frames whose output fits in `space` frames.
    size_t input_frames(size_t space) const {
        if (in_ == out_) return space;
        return static_cast<size_t>((static_cast<uint64_t>(space) * in_ + position_) / out_);
    }
    // Appends the output for `frames` interleaved stereo frames to `out`.
    void process(const float* in, size_t frames, std::vector<float>& out) {
        if (in_ == out_) {
            out.insert(out.end(), in, in + frames * 2);
            remember(in, frames);
            return;
        }
        window_.assign(history_.begin(), history_.end());
        window_.insert(window_.end(), in, in + frames * 2);
        const uint64_t end = static_cast<uint64_t>(frames) * out_;
        for (; position_ < end; position_ += in_) {
            // The taps end on input frame position_/out_ of this call; the history precedes it.
            const float* tap = window_.data() + (position_ / out_) * 2;
            const uint64_t scaled = (position_ % out_) * kPhases;
            const float* row = table_.data() + (scaled / out_) * kTaps;
            const float blend = static_cast<float>(scaled % out_) / static_cast<float>(out_);
            float left = 0, right = 0;
            for (size_t t = 0; t < kTaps; ++t) {
                const float weight = row[t] + (row[t + kTaps] - row[t]) * blend;
                left += weight * tap[t * 2];
                right += weight * tap[t * 2 + 1];
            }
            out.push_back(left);
            out.push_back(right);
        }
        position_ -= end;
        remember(in, frames);
    }
private:
    static constexpr size_t kPhases = 256;
    static constexpr size_t kHistory = (kTaps - 1) * 2;
    // Zeroth-order modified Bessel function, for the Kaiser window.
    static double bessel_i0(double x) {
        double sum = 1, term = 1;
        for (int k = 1; k < 32; ++k) {
            term *= (x / (2 * k)) * (x / (2 * k));
            sum += term;
        }
        return sum;
    }
    void build_table() {
        constexpr double kPi = 3.14159265358979323846, kBeta = 8.0, kHalf = kTaps / 2.0;
        // Pass up to 92% of the lower rate's Nyquist frequency.
        const double cutoff = 0.92 * std::min(1.0, static_cast<double>(out_) / in_);
        table_.resize((kPhases + 1) * kTaps);
        for (size_t p = 0; p <= kPhases; ++p) {
            float* row = table_.data() + p * kTaps;
            double sum = 0;
            for (size_t t = 0; t < kTaps; ++t) {
                const double x = static_cast<double>(t) - (kHalf - 1) - static_cast<double>(p) / kPhases;
                const double angle = kPi * cutoff * x, edge = 1 - (x / kHalf) * (x / kHalf);
                const double sinc = angle != 0 ? std::sin(angle) / angle : 1;
                const double window = edge > 0 ? bessel_i0(kBeta * std::sqrt(edge)) / bessel_i0(kBeta) : 0;
                row[t] = static_cast<float>(sinc * window);
                sum += row[t];
            }
            for (size_t t = 0; t < kTaps; ++t) row[t] = static_cast<float>(row[t] / sum);  // unity gain at DC
        }
    }
    // Keeps the last kTaps-1 input frames for the next call.
    void remember(const float* in, size_t frames) {
        const size_t added = frames * 2;
        if (added >= kHistory) {
            std::copy(in + added - kHistory, in + added, history_.begin());
        } else {
            std::copy(history_.begin() + added, history_.end(), history_.begin());
            std::copy(in, in + added, history_.end() - added);
        }
    }
    uint32_t in_ = 0, out_ = 0;
    uint64_t position_ = 0;  // of the next output frame, from the next call's first input frame, times out_
    std::array<float, kHistory> history_{};
    std::vector<float> table_, window_;
};
}  // namespace arm64emu
