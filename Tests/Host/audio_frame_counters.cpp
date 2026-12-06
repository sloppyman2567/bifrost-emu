// Audio mixer: frame counters, the fixed output format, per-stream conversion, delay and drain.
#include "System/Audio/Audio.hpp"
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "audio counter check failed at %d: %s\n", __LINE__, #x); return 1; } } while (0)
namespace {
// 1 kHz at 44.1 kHz resampled to 48 kHz in writes of `chunk` frames.
std::vector<float> resampled(size_t chunk) {
    arm64emu::StreamResampler resampler;
    resampler.configure(44100, 48000);
    std::vector<float> in(4410 * 2), out;
    for (size_t f = 0; f < 4410; ++f) in[f * 2] = in[f * 2 + 1] = 0.5f * std::sin(2 * 3.14159265358979 * 1000 * f / 44100);
    for (size_t at = 0; at < 4410; at += chunk) {
        const size_t frames = std::min(chunk, 4410 - at), expected = resampler.output_frames(frames), before = out.size();
        resampler.process(in.data() + at * 2, frames, out);
        if (out.size() - before != expected * 2) return {};
    }
    return out;
}
int conversion_checks() {
    // The output length does not depend on how the input is sliced, and neither does a sample of it.
    const auto whole = resampled(4410);
    CHECK(whole.size() == 4800 * 2);
    for (size_t chunk : {1, 64, 256, 441}) CHECK(resampled(chunk) == whole);
    // Past the filter's start-up it is the same wave, kTaps/2 input frames late.
    const double lag = arm64emu::StreamResampler::kTaps / 2 / 44100.0;
    for (size_t f = 64; f < 4800; ++f)
        CHECK(std::fabs(whole[f * 2] - 0.5 * std::sin(2 * 3.14159265358979 * 1000 * (f / 48000.0 - lag))) < 0.001);
    const auto mono = arm64emu::stereo_gains({}, 1);
    CHECK(mono[0].left == 1 && mono[0].right == 1);
    const auto stereo = arm64emu::stereo_gains({}, 2);
    CHECK(stereo[0].left == 1 && stereo[0].right == 0 && stereo[1].left == 0 && stereo[1].right == 1);
    // 5.1: the centre reaches both sides, a surround its own; ALSA puts the surrounds before the centre.
    const auto android = arm64emu::stereo_gains({}, 6);
    CHECK(android[2].left > 0.7f && android[2].right > 0.7f && android[4].left > 0.7f && android[4].right == 0);
    const auto alsa = arm64emu::stereo_gains(arm64emu::alsa_speakers(6), 6);
    CHECK(alsa[4].left > 0.7f && alsa[4].right > 0.7f && alsa[2].left > 0.7f && alsa[2].right == 0);
    return 0;
}
int delay_and_drain_checks(arm64emu::Audio& audio) {
    using namespace std::chrono;
    const int stream = audio.stream_open(arm64emu::PCM_FMT_S16, 22050, 1);
    std::vector<uint8_t> quarter_second(5512 * 2);
    CHECK(audio.stream_write(stream, arm64emu::PCM_FMT_S16, 22050, 1, quarter_second.data(), quarter_second.size()) == 5512);
    size_t queued, capacity;
    audio.stream_pause(stream, true);
    CHECK(audio.stream_buffer_info(stream, 22050, queued, capacity) && queued <= 5512 && capacity > 5512);
    auto start = steady_clock::now();
    audio.stream_drain(stream);  // a paused stream never empties: drain gives up
    CHECK(audio.stream_delay(stream) > milliseconds(150) && steady_clock::now() - start < seconds(1));
    audio.stream_pause(stream, false);
    start = steady_clock::now();
    audio.stream_drain(stream);
    CHECK(steady_clock::now() - start > milliseconds(150) && audio.stream_delay(stream) == nanoseconds::zero());
    uint64_t written, read;
    CHECK(audio.stream_frame_counters(stream, written, read) && written == 5512 && read == 5512);
    // Downsampling in writes too short to yield output still reads every frame.
    const int fast = audio.stream_open(arm64emu::PCM_FMT_S16, 192000, 1);
    for (int i = 0; i < 9; ++i)
        CHECK(audio.stream_write(fast, arm64emu::PCM_FMT_S16, 192000, 1, quarter_second.data(), 2) == 1);
    audio.stream_drain(fast);
    CHECK(audio.stream_frame_counters(fast, written, read) && written == 9 && read == 9);
    audio.stream_close(stream);
    audio.stream_close(fast);
    return 0;
}
}  // namespace
int main() {
    setenv("SDL_AUDIODRIVER", "dummy", 1);
    if (conversion_checks()) return 1;
    arm64emu::Audio audio;
    // What opens first does not choose the output: it stays 48 kHz stereo.
    const int first = audio.stream_open(arm64emu::PCM_FMT_S16, 8000, 1);
    uint32_t rate, period;
    audio.output_config(rate, period);
    CHECK(first && rate == 48000 && audio.sample_rate() == 48000 && audio.channels() == 2);
    audio.stream_close(first);
    int stereo = audio.stream_open(arm64emu::PCM_FMT_F32, 48000, 2);
    int mono = audio.stream_open(arm64emu::PCM_FMT_S16, 24000, 1);
    CHECK(stereo && mono);
    audio.stream_pause(stereo, true);
    audio.stream_pause(mono, true);
    std::vector<uint8_t> floats(4800 * 8), shorts(2400 * 2);
    CHECK(audio.stream_write(stereo, arm64emu::PCM_FMT_F32, 48000, 2, floats.data(), floats.size()) == 4800);
    CHECK(audio.stream_write(mono, arm64emu::PCM_FMT_S16, 24000, 1, shorts.data(), shorts.size()) == 2400);
    uint64_t written, read;
    CHECK(audio.stream_frame_counters(stereo, written, read) && written == 4800 && read == 0);
    CHECK(audio.stream_frame_counters(mono, written, read) && written == 2400 && read == 0);
    audio.stream_pause(stereo, false);
    audio.stream_pause(mono, false);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while ((audio.stream_delay(stereo).count() || audio.stream_delay(mono).count()) && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK(audio.stream_frame_counters(stereo, written, read) && written == 4800 && read == 4800);
    CHECK(audio.stream_frame_counters(mono, written, read) && written == 2400 && read == 2400);
    audio.stream_pause(mono, true);
    CHECK(audio.stream_write(mono, arm64emu::PCM_FMT_S16, 24000, 1, shorts.data(), shorts.size()) == 2400);
    audio.stream_clear(mono);
    CHECK(audio.stream_frame_counters(mono, written, read) && written == 4800 && read == 4800);
    audio.stream_pause(stereo, true);
    floats.resize(48000 * 8);
    auto accepted = audio.stream_write(stereo, arm64emu::PCM_FMT_F32, 48000, 2, floats.data(), floats.size());
    CHECK(accepted > 0 && accepted < 48000);
    CHECK(audio.stream_frame_counters(stereo, written, read) && written == uint64_t(4800 + accepted) && read == 4800);
    CHECK(audio.stream_write(stereo, arm64emu::PCM_FMT_F32, 48000, 2, floats.data(), floats.size()) == 0);
    CHECK(audio.stream_frame_counters(stereo, written, read) && written == uint64_t(4800 + accepted));
    audio.stream_close(mono);
    CHECK(!audio.stream_frame_counters(mono, written, read));
    CHECK(audio.stream_frame_counters(stereo, written, read));
    audio.stream_close(stereo);
    if (delay_and_drain_checks(audio)) return 1;
    std::puts("audio_frame_counters: checks passed");
}
