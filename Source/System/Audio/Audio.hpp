// Audio.hpp — Audio backend for bifrost-emu.
//
// Multi-stream mixer modeled on real SDL2/SDL3:
// ONE physical host device (SDL2 callback, or none) plus N logical streams —
// one per guest audio device. The output is always 48 kHz stereo float,
// whatever the guest opens first: each stream converts its own sample format,
// channels (StereoDownmix.hpp) and rate (StreamResampler.hpp) into its ring of
// output frames at push time. The device callback sums every non-paused stream
// and clips — exactly how SDL mixes simultaneous logical devices. Backpressure
// is per-stream (ring full ⇒ write accepts 0), so one chatty guest device can
// never starve another (the old shared-ring design let music permanently pin
// the global level and silently kill sfx).
//
//   1. SDL2 (build with USE_SDL2=1) — the host device.
//   2. No device (headless, or SDL could not open one) — streams drain at the
//      output rate; bytes_pushed() counter + optional WAV dump for tests.
#pragma once
#include "System/Audio/StereoDownmix.hpp"
#include "System/Audio/StreamDeclick.hpp"
#include "System/Audio/StreamResampler.hpp"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <vector>
namespace arm64emu {
// Sample-format tags for the push APIs. Kept as plain constants so thunk
// arms can pass SDL/ALSA/OpenAL/AAudio enum values through a tiny mapping
// without pulling host headers in.
enum PcmFormat : uint32_t {
    PCM_FMT_U8  = 1,   // unsigned 8-bit
    PCM_FMT_S16 = 2,   // signed 16-bit host-endian
    PCM_FMT_S24 = 3,   // signed 24-bit in 4-byte container (low 3 bytes)
    PCM_FMT_F32 = 4,   // IEEE float32
    PCM_FMT_S8 = 6,    // signed 8-bit
    PCM_FMT_S32 = 5,   // signed 32-bit host-endian
};
inline uint8_t pcm_fmt_size(uint32_t f) {
    switch (f) {
        case PCM_FMT_U8: case PCM_FMT_S8: return 1;
        case PCM_FMT_S16: return 2;
        case PCM_FMT_F32: return 4;
        case PCM_FMT_S32: return 4;  // 32-bit container
        case PCM_FMT_S24: return 4;  // 24-in-32 container
        default: return 0;
    }
}
class Audio {
public:
    // The mixer's output, which the host device is opened with.
    static constexpr uint32_t kOutputRate = 48000;
    static constexpr uint8_t kOutputChannels = 2;
    Audio();
    ~Audio();
    // ── Logical stream API (one per guest audio device) ───────────────
    // Opens (lazily) the physical device on first use. Returns a stream
    // id > 0, or 0 on failure.
    // `min_frames` (in the caller's `rate` frames) grows the stream ring so it
    // holds at least that many; 0 keeps the default size. `speakers` names the
    // channels when the guest API's order is not the default one.
    int stream_open(uint32_t fmt, uint32_t rate, uint8_t ch, size_t min_frames = 0,
                    const SpeakerLayout& speakers = {});
    void stream_close(int id);
    void stream_pause(int id, bool paused);
    bool stream_paused(int id);
    // Drop any queued-but-unplayed frames of THIS stream only.
    void stream_clear(int id);
    // Queued-but-unplayed frames and ring capacity in the caller's input-frame
    // units, atomically sampled. A write of `capacity - queued` frames fits.
    bool stream_buffer_info(int id, uint32_t input_rate, size_t& queued, size_t& capacity);
    // Lifetime counters in this stream's input frames; clear/flush never resets them.
    bool stream_frame_counters(int id, uint64_t& written, uint64_t& read);
    // Time until everything written to the stream has been played: what is
    // still in its ring plus what the host device holds of it. The host sound
    // server's own latency is not visible through SDL2. 0 for an unknown id.
    std::chrono::nanoseconds stream_delay(int id);
    // Blocks until stream_delay() reaches 0. Gives up on a stream that stops
    // advancing (paused, or a stalled device), or a second after what was
    // queued on entry should have been played.
    void stream_drain(int id);
    // Format-converting push into the stream's own ring. `data` is
    // interleaved samples in `fmt` at `rate` Hz / `ch` channels. Converts
    // to the output rate and channels and stores in the stream ring. Returns
    // INPUT FRAMES ACCEPTED, as many as fit; 0 when the stream ring is full
    // (caller retries later).
    ssize_t stream_write(int id, uint32_t fmt, uint32_t rate, uint8_t ch,
                         const uint8_t* data, size_t bytes);
    // Total PCM bytes accepted through any push path since construction
    // (test/diagnostic counter — headless tests key off this).
    uint64_t bytes_pushed() const { return bytes_pushed_.load(std::memory_order_relaxed); }
    // Snapshot for Android's primary-output queries; valid before first open.
    void output_config(uint32_t& rate, uint32_t& frames);
    // Open streams that are started (not paused): Android's active outputs.
    size_t active_streams();
    void close();
    bool ready() const { return opened_; }
    uint32_t sample_rate() const { return kOutputRate; }
    uint8_t channels() const { return kOutputChannels; }
    uint8_t sample_size() const { return sizeof(float); }
    // Dump the audio buffer to a WAV file (for headless testing).
    // Captures ALL bytes written since the device opened, even if a real audio
    // device was active (useful for regression testing).
    bool dump_to_wav(const std::string& path);
private:
    using Clock = std::chrono::steady_clock;
    // One logical stream. Producers (guest threads) and the consumer
    // (device callback) all take mu_ — traffic is tiny (≤16 KiB pushes
    // every few ms vs ~47 pulls/s), correctness beats lock-freedom here.
    struct Stream {
        uint8_t ch = 2;                 // channel count `speakers` describes
        SpeakerLayout speakers{};
        StreamResampler resampler;
        std::vector<float> ring;        // stereo float frames @ kOutputRate
        size_t head = 0, tail = 0;      // monotonic frame counters
        size_t cap_frames = 0;          // power of two
        bool paused = false;
        uint64_t frames_written = 0, frames_read = 0;
        struct FrameBatch { uint64_t input, output, consumed = 0, credited = 0; };
        std::deque<FrameBatch> frame_batches;
        Clock::time_point audible_until{};  // when the host device has played what it took
        StreamDeclick declick;          // mixer only, under mu_
    };
    // Long enough that a stream dropping out is not heard as a pop, too short to hear as a fade.
    static constexpr uint32_t kDeclickMillis = 3;
    static std::chrono::nanoseconds frames_duration_(uint64_t frames) {
        return std::chrono::nanoseconds(frames * 1000000000u / kOutputRate);
    }
    // Input frames of capacity never offered to a writer: converting between rates rounds by up to two
    // output frames either way.
    static size_t held_back_frames_(uint32_t rate) {
        return rate == kOutputRate ? 0 : 2 * (rate / kOutputRate + 1);
    }
    // Removes n frames the output has taken from a stream, crediting them to its read counter.
    void consume_frames_locked_(Stream& s, size_t n);
    // With no host device nothing pulls the streams: drain them at the output rate, as a silent device would.
    void drain_without_device_locked_();
    Clock::time_point drained_until_{};
    bool drain_started_ = false;
    bool opened_ = false;               // output open (with or without a host device)
    uint32_t output_frames_ = 1024;     // host device period
    int next_stream_id_ = 0;            // monotonic; 0 = invalid
    std::map<int, Stream> streams_;     // under mu_
    std::vector<uint8_t> buffer_;       // accumulated PCM for WAV dump
    uint32_t dump_fmt_ = 0, dump_rate_ = 0;  // format of the first bytes in buffer_, for its header
    uint8_t dump_channels_ = 0;
    std::atomic<uint64_t> bytes_pushed_{0};
    std::mutex mu_;                     // protects streams_, buffer_
    static constexpr size_t kStreamRingBytes = 128 * 1024;  // ~340 ms of output frames
    // ── physical device state ─────────────────────────────
    uint32_t sdl_audio_dev_ = 0;        // 0 = no SDL2 device
    std::mutex sdl_mu_;                 // protects sdl_audio_dev_ open/close
    // Open the SDL2 audio device in the output format. Returns true on
    // success. Sets sdl_audio_dev_.
    bool open_sdl2_();
    // Close the SDL2 audio device. No-op if not open.
    void close_sdl2_();
    void open_device_locked_();
    void close_device_locked_();
    // Convert input frames and append to a stream ring; returns INPUT frames
    // accepted, 0 = ring full. mu_ held.
    ssize_t push_frames_locked_(Stream& s, uint32_t fmt, uint32_t rate,
                                uint8_t ch, const uint8_t* data,
                                size_t frames_in);
    // Device callback: sum non-paused streams → clip.
    static void mixer_callback_(void* userdata, uint8_t* stream, int len);
    std::vector<float> stereo_;  // a push's frames in stereo, at the input rate (under mu_)
    std::vector<float> conv_;    // the same at the output rate (under mu_)
    std::vector<float> mix_;     // mixer callback scratch (under mu_)
};
} // namespace arm64emu
