// Audio.cpp — Audio backend implementation.
//
// multi-stream mixer modeled on real SDL2/SDL3.
// One physical host device in a fixed output format; each guest audio device
// gets its own logical stream with an independent float ring (converted to the
// output format at push time). The device callback sums all non-paused
// streams — so a music queue and an sfx queue play SIMULTANEOUSLY the way real
// SDL mixes, instead of interleaving sequentially in one shared ring (the old
// design starved sfx whenever music kept the global level pinned, and
// ClearQueuedAudio wiped every device at once).
#include "System/Audio/Audio.hpp"
#include "System/Core/DebugFlags.hpp"
#if defined(BIFROST_USE_SDL2)
#  include <SDL2/SDL.h>
#endif
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
namespace arm64emu {
// ── Constructor / Destructor ───────────────────────────────────────────
Audio::Audio() = default;
void Audio::output_config(uint32_t& rate, uint32_t& frames) {
    std::lock_guard<std::mutex> lock(mu_);
    rate = kOutputRate;
    frames = output_frames_;
}
size_t Audio::active_streams() {
    std::lock_guard<std::mutex> lock(mu_);
    size_t active = 0;
    for (const auto& entry : streams_) active += !entry.second.paused;
    return active;
}
Audio::~Audio() {
    close();
}
// ── sample conversion helpers ──────────────────────────────────────────
namespace {
inline float load_sample(uint32_t fmt, const uint8_t* p) {
    switch (fmt) {
        case PCM_FMT_S8: return static_cast<int8_t>(p[0]) / 128.0f;
        case PCM_FMT_U8:  return (static_cast<int>(p[0]) - 128) / 128.0f;
        case PCM_FMT_S16: {
            int16_t v;
            memcpy(&v, p, 2);
            return v / 32768.0f;
        }
        case PCM_FMT_S24: {
            // signed 24-bit in low bytes of a 32-bit container
            int32_t v = static_cast<int32_t>(p[0]) |
                        (static_cast<int32_t>(p[1]) << 8) |
                        (static_cast<int32_t>(p[2]) << 16);
            if (v & 0x800000) v -= 0x1000000;
            return v / 8388608.0f;
        }
        case PCM_FMT_S32: {
            int32_t v;
            memcpy(&v, p, 4);
            return v / 2147483648.0f;
        }
        case PCM_FMT_F32: {
            float v;
            memcpy(&v, p, 4);
            return v;
        }
        default: return 0.0f;
    }
}
// Interleaved guest frames → interleaved stereo float, still at the input rate.
void to_stereo(uint32_t fmt, uint8_t ch, const SpeakerLayout& speakers,
               const uint8_t* data, size_t frames, std::vector<float>& out) {
    const uint8_t fsz = pcm_fmt_size(fmt);
    const auto gains = stereo_gains(speakers, ch);
    const size_t used = std::min<size_t>(ch, gains.size());
    out.resize(frames * 2);
    for (size_t i = 0; i < frames; i++) {
        float left = 0, right = 0;
        for (size_t c = 0; c < used; c++) {
            const float value = load_sample(fmt, data + (i * ch + c) * fsz);
            left += gains[c].left * value;
            right += gains[c].right * value;
        }
        out[i * 2] = left;
        out[i * 2 + 1] = right;
    }
}
}  // namespace
// ── physical device ────────────────────────────────────────────────────
void Audio::open_device_locked_() {
    if (opened_) return;
#if defined(BIFROST_USE_SDL2)
    open_sdl2_();
#endif
    // Without a device the streams still drain (drain_without_device_locked_).
    opened_ = true;
    buffer_.clear();
    dump_rate_ = 0;
}
void Audio::close_device_locked_() {
    drain_started_ = false;
#if defined(BIFROST_USE_SDL2)
    close_sdl2_();
#endif
    opened_ = false;
}
// ── logical streams ────────────────────────────────────────────────────
int Audio::stream_open(uint32_t fmt, uint32_t rate, uint8_t ch, size_t min_frames,
                       const SpeakerLayout& speakers) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!rate || !ch || !pcm_fmt_size(fmt)) return 0;
    open_device_locked_();
    Stream s;
    s.ch = ch;
    s.speakers = speakers;
    s.cap_frames = 1;
    // The ring is in output frames; the request is in the caller's (with the
    // frames stream_buffer_info holds back).
    const size_t wanted = min_frames
        ? ((min_frames + held_back_frames_(rate)) * static_cast<uint64_t>(kOutputRate) + rate - 1) / rate : 0;
    while (s.cap_frames * kOutputChannels * sizeof(float) < kStreamRingBytes ||
           s.cap_frames < wanted)
        s.cap_frames <<= 1;
    s.ring.assign(s.cap_frames * kOutputChannels, 0.0f);
    const int id = ++next_stream_id_;
    streams_.emplace(id, std::move(s));
    return id;
}
void Audio::stream_close(int id) {
    std::lock_guard<std::mutex> lock(mu_);
    streams_.erase(id);
}
void Audio::stream_pause(int id, bool paused) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = streams_.find(id);
    if (it != streams_.end()) it->second.paused = paused;
}
bool Audio::stream_paused(int id) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = streams_.find(id);
    return it != streams_.end() && it->second.paused;
}
void Audio::stream_clear(int id) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = streams_.find(id);
    if (it != streams_.end()) {
        it->second.head = 0;
        it->second.tail = 0;
        it->second.frame_batches.clear();
        it->second.resampler.reset();  // its history belongs to the dropped audio
        // Discarded frames count as read, like an AudioTrack flush.
        it->second.frames_read = it->second.frames_written;
    }
}
bool Audio::stream_buffer_info(int id, uint32_t rate, size_t& queued, size_t& capacity) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = streams_.find(id);
    if (it == streams_.end() || !rate) return false;
    drain_without_device_locked_();
    const auto& s = it->second;
    capacity = s.cap_frames * static_cast<uint64_t>(rate) / kOutputRate;
    capacity -= std::min<size_t>(capacity, held_back_frames_(rate));
    // The counters are exact in input frames; converting the ring fill would not be.
    queued = std::min<uint64_t>(s.frames_written - s.frames_read, capacity);
    return true;
}
bool Audio::stream_frame_counters(int id, uint64_t& written, uint64_t& read) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = streams_.find(id);
    if (it == streams_.end()) return false;
    drain_without_device_locked_();
    written = it->second.frames_written;
    read = it->second.frames_read;
    return true;
}
std::chrono::nanoseconds Audio::stream_delay(int id) {
    std::lock_guard<std::mutex> lock(mu_);
    drain_without_device_locked_();
    auto it = streams_.find(id);
    if (it == streams_.end()) return {};
    const Stream& s = it->second;
    std::chrono::nanoseconds delay = frames_duration_(s.tail - s.head);
    const auto now = Clock::now();
    if (s.audible_until > now) delay += s.audible_until - now;
    return delay;
}
void Audio::stream_drain(int id) {
    using namespace std::chrono;
    auto advanced = Clock::now();
    // Bounds a stream another thread keeps feeding: a second past what is queued now.
    const auto deadline = advanced + stream_delay(id) + seconds(1);
    nanoseconds least = nanoseconds::max();
    for (;;) {
        const nanoseconds left = stream_delay(id);
        if (left <= nanoseconds::zero()) return;
        const auto now = Clock::now();
        if (left < least) {
            least = left;
            advanced = now;
        } else if (now - advanced > milliseconds(200)) {
            return;
        }
        if (now > deadline) return;
        std::this_thread::sleep_for(std::min<nanoseconds>(left, milliseconds(5)));
    }
}
ssize_t Audio::stream_write(int id, uint32_t fmt, uint32_t rate, uint8_t ch,
                            const uint8_t* data, size_t bytes) {
    const uint8_t fsz = pcm_fmt_size(fmt);
    if (!fsz || !ch || !rate) return -1;
    const size_t frame_sz_in = static_cast<size_t>(fsz) * ch;
    const size_t frames_in = bytes / frame_sz_in;
    if (!frames_in) return 0;
    std::lock_guard<std::mutex> lock(mu_);
    auto it = streams_.find(id);
    if (it == streams_.end()) return -1;
    return push_frames_locked_(it->second, fmt, rate, ch, data, frames_in);
}
void Audio::close() {
    std::lock_guard<std::mutex> lock(mu_);
    streams_.clear();
    if (opened_) close_device_locked_();
}
// push_frames_locked_ — convert input frames and append to a stream ring.
// mu_ held. Returns INPUT frames accepted (0 = full).
ssize_t Audio::push_frames_locked_(Stream& s, uint32_t fmt, uint32_t rate,
                                   uint8_t ch, const uint8_t* data,
                                   size_t frames_in) {
    const size_t frame_sz_in = static_cast<size_t>(pcm_fmt_size(fmt)) * ch;
    drain_without_device_locked_();
    // PARTIAL acceptance: take as many whole INPUT frames as fit in the
    // ring after conversion (guests may push multi-second buffers in one
    // write — all-or-nothing would deadlock a write-retry loop).
    s.resampler.configure(rate, kOutputRate);
    const size_t free_frames = s.cap_frames - (s.tail - s.head);
    const size_t accept_in = std::min(frames_in, s.resampler.input_frames(free_frames));
    if (!accept_in) return 0;
    to_stereo(fmt, ch, ch == s.ch ? s.speakers : SpeakerLayout{}, data, accept_in, stereo_);
    conv_.clear();
    s.resampler.process(stereo_.data(), accept_in, conv_);
    const size_t out_frames = conv_.size() / kOutputChannels;
    const size_t mask = s.cap_frames * kOutputChannels - 1;
    for (size_t i = 0; i < conv_.size(); i++)
        s.ring[(s.tail * kOutputChannels + i) & mask] = conv_[i];
    s.tail += out_frames;
    s.frames_written += accept_in;
    // Downsampling can turn a very short write into no output: its input is read with the batch before it.
    if (out_frames) s.frame_batches.push_back({accept_in, out_frames});
    else if (!s.frame_batches.empty()) s.frame_batches.back().input += accept_in;
    else s.frames_read += accept_in;
    bytes_pushed_.fetch_add(accept_in * frame_sz_in, std::memory_order_relaxed);
    // Optional WAV dump records the guest's own bytes (pre-conversion),
    // matching the old headless behavior.
    static const auto& debug = sys_dbg();
    if (debug.audio_dump) {
        if (!dump_rate_) {
            dump_fmt_ = fmt;
            dump_rate_ = rate;
            dump_channels_ = ch;
        }
        buffer_.insert(buffer_.end(), data, data + accept_in * frame_sz_in);
    }
    // The same bytes, written as they arrive (DebugFlags::audio_dump_raw).
    static FILE* const raw_dump = debug.audio_dump_raw.empty() ? nullptr : fopen(debug.audio_dump_raw.c_str(), "wb");
    if (raw_dump) {
        fwrite(data, 1, accept_in * frame_sz_in, raw_dump);
        fflush(raw_dump);
    }
    return static_cast<ssize_t>(accept_in);
}
bool Audio::dump_to_wav(const std::string& path) {
    std::lock_guard<std::mutex> lock(mu_);
    if (buffer_.empty()) return false;
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return false;
    size_t write_size = buffer_.size();
    if (write_size > 0xFFFFFFFFULL) write_size = 0xFFFFFFFFULL;
    uint32_t data_size = static_cast<uint32_t>(write_size);
    const uint8_t sample_size = pcm_fmt_size(dump_fmt_);
    uint32_t byte_rate = dump_rate_ * dump_channels_ * sample_size;
    uint16_t block_align = dump_channels_ * sample_size;
    uint16_t bits_per_sample = sample_size * 8;
    fwrite("RIFF", 1, 4, f);
    uint32_t riff_size = 36 + data_size;
    fwrite(&riff_size, 4, 1, f);
    fwrite("WAVE", 1, 4, f);
    fwrite("fmt ", 1, 4, f);
    uint32_t fmt_size = 16;
    fwrite(&fmt_size, 4, 1, f);
    uint16_t audio_format = dump_fmt_ == PCM_FMT_F32 ? 3 : 1;  // IEEE float : PCM
    fwrite(&audio_format, 2, 1, f);
    uint16_t channels_u16 = dump_channels_;
    fwrite(&channels_u16, 2, 1, f);
    fwrite(&dump_rate_, 4, 1, f);
    fwrite(&byte_rate, 4, 1, f);
    fwrite(&block_align, 2, 1, f);
    fwrite(&bits_per_sample, 2, 1, f);
    fwrite("data", 1, 4, f);
    fwrite(&data_size, 4, 1, f);
    fwrite(buffer_.data(), 1, write_size, f);
    fclose(f);
    return true;
}
// ── device callback: the MIXER ─────────────────────────────────────────
// Runs on the SDL2 audio thread (~47×/s). Sums every non-paused stream's
// float ring into one mix buffer and clips. A starved stream contributes
// silence for its missing frames — exactly real-SDL underrun behavior.
void Audio::mixer_callback_(void* userdata, uint8_t* stream, int len) {
    auto* self = static_cast<Audio*>(userdata);
    if (!self || len <= 0) return;
    static const bool stats = [] { const char* e=getenv("BIFROST_AUDIO_STATS"); return e&&e[0]=='1'; }();
    static uint32_t stat_tick = 0;
    ++stat_tick;
    constexpr size_t dch = kOutputChannels;
    const auto milliseconds_of = [](uint64_t frames) {
        return static_cast<unsigned long long>(frames * 1000 / kOutputRate);
    };
    if (stats && stat_tick % 92 == 1) {
        // ~2 s heartbeat: callback count + per-stream backlog
        fprintf(stderr, "[audio-hb] cbs=%u streams=", stat_tick);
        std::lock_guard<std::mutex> lk(self->mu_);
        for (auto& [id, st] : self->streams_)
            fprintf(stderr, "%d:%llums%s ", id, milliseconds_of(st.tail - st.head),
                    st.paused ? "(p)" : "");
        fprintf(stderr, "\n");
    }
    const size_t frames_needed = static_cast<size_t>(len) / (sizeof(float) * dch);
    std::lock_guard<std::mutex> lock(self->mu_);
    self->mix_.assign(frames_needed * dch, 0.0f);
    std::vector<float>& mix = self->mix_;
    const size_t fade = kOutputRate * kDeclickMillis / 1000;
    const auto now = Clock::now();
    const auto period = frames_duration_(frames_needed);
    for (auto& [id, s] : self->streams_) {
        (void)id;
        const size_t avail = s.tail - s.head;
        const size_t n = s.paused ? 0 : std::min(avail, frames_needed);
        const size_t mask = s.cap_frames * dch - 1;
        const float* rp = s.ring.data();
        const size_t head = s.head;
        s.declick.mix(mix.data(), frames_needed, n, dch, fade, [&](size_t f, size_t c) {
            return rp[(((head + f) * dch) & mask) + c];
        });
        if (s.paused) continue;
        if (stats && stat_tick % 46 == 0)
            fprintf(stderr, "[mixer] st=%d paused=%d queued=%llums fed=%llums cap=%llums\n",
                    id, (int)s.paused, milliseconds_of(s.tail - s.head),
                    milliseconds_of(n), milliseconds_of(s.cap_frames));
        self->consume_frames_locked_(s, n);
        // The device plays what a callback hands it after the buffer it is
        // already playing; several early callbacks queue up behind each other.
        if (n)
            s.audible_until = std::min(std::max(s.audible_until, now + period) + frames_duration_(n),
                                       now + 4 * period);
    }
    // Clip into the output stream.
    for (size_t i = 0; i < frames_needed * dch; i++) {
        const float sample = std::max(-1.0f, std::min(1.0f, mix[i]));
        memcpy(stream + i * sizeof(float), &sample, sizeof(float));
    }
}
void Audio::consume_frames_locked_(Stream& s, size_t n) {
    s.head += n;
    size_t remaining = n;
    while (remaining && !s.frame_batches.empty()) {
        auto& batch = s.frame_batches.front();
        uint64_t take = std::min<uint64_t>(remaining, batch.output - batch.consumed);
        batch.consumed += take;
        remaining -= take;
        uint64_t credit = batch.consumed == batch.output ? batch.input :
            static_cast<uint64_t>((static_cast<__uint128_t>(batch.consumed) * batch.input) / batch.output);
        s.frames_read += credit - batch.credited;
        batch.credited = credit;
        if (batch.consumed == batch.output) s.frame_batches.pop_front();
    }
}
void Audio::drain_without_device_locked_() {
    if (!opened_) return;
#if defined(BIFROST_USE_SDL2)
    if (sdl_audio_dev_) return;
#endif
    const auto now = std::chrono::steady_clock::now();
    if (!drain_started_) {
        drain_started_ = true;
        drained_until_ = now;
        return;
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(now - drained_until_).count();
    const uint64_t frames = static_cast<__uint128_t>(elapsed) * kOutputRate / 1000000000u;
    if (!frames) return;
    drained_until_ += std::chrono::nanoseconds(static_cast<uint64_t>(static_cast<__uint128_t>(frames) * 1000000000u / kOutputRate));
    for (auto& [id, s] : streams_) {
        (void)id;
        if (!s.paused) consume_frames_locked_(s, std::min<uint64_t>(s.tail - s.head, frames));
    }
}
// ── SDL2 backend ─────────────────────────────────────────────
#if defined(BIFROST_USE_SDL2)
bool Audio::open_sdl2_() {
    std::lock_guard<std::mutex> g(sdl_mu_);
    if (!SDL_WasInit(SDL_INIT_AUDIO)) {
        if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
            if (getenv("BIFROST_AUDIO_VERBOSE")) {
                fprintf(stderr, "[audio] SDL_InitSubSystem(AUDIO) failed: %s\n",
                        SDL_GetError());
            }
            return false;
        }
    }
    SDL_AudioSpec want{};
    want.freq = static_cast<int>(kOutputRate);
    want.channels = kOutputChannels;
    want.format = AUDIO_F32SYS;
    want.samples = static_cast<uint16_t>(output_frames_);  // ~21 ms
    want.callback = mixer_callback_;
    want.userdata = this;
    SDL_AudioSpec got{};
    sdl_audio_dev_ = SDL_OpenAudioDevice(nullptr, 0, &want, &got, 0);
    if (sdl_audio_dev_ == 0) {
        if (getenv("BIFROST_AUDIO_VERBOSE")) {
            fprintf(stderr, "[audio] SDL_OpenAudioDevice failed: %s\n",
                    SDL_GetError());
        }
        return false;
    }
    // With no allowed changes SDL converts to the host's format itself; only the period may differ.
    output_frames_ = got.samples;
    SDL_PauseAudioDevice(sdl_audio_dev_, 0);
    if (getenv("BIFROST_AUDIO_VERBOSE")) {
        fprintf(stderr, "[audio] SDL2 audio device opened: %u Hz, %u ch float, "
                "%u frames (device=%u)\n",
                kOutputRate, unsigned(kOutputChannels), output_frames_, sdl_audio_dev_);
    }
    return true;
}
void Audio::close_sdl2_() {
    std::lock_guard<std::mutex> g(sdl_mu_);
    if (sdl_audio_dev_ != 0) {
        fprintf(stderr, "[audio] HOST DEVICE CLOSE dev=%u\n", sdl_audio_dev_);
        SDL_CloseAudioDevice(sdl_audio_dev_);
        sdl_audio_dev_ = 0;
    }
}
#endif  // BIFROST_USE_SDL2
} // namespace arm64emu
