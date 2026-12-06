// StereoDownmix.hpp — folds a stream's channels into the mixer's stereo output.
//
// A layout names the speaker behind each interleaved channel as a bit of Android's output channel mask
// (FRONT_LEFT is bit 0; AAudio, SDL and WAVE number the common speakers the same way). The gains are
// Android's stereo downmix matrix (platform/system/media, audio_utils ChannelMix.h): a side's speakers stay
// on that side, centres feed both, front speakers at full level, centre and surrounds at -3 dB, LFE and back
// centre at half. Nothing is normalised; the mixer clips the sum.
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
namespace arm64emu {
inline constexpr size_t kMaxStreamChannels = 8;  // further channels are not heard
// One speaker bit per interleaved channel; all zero means the channel count's default layout.
using SpeakerLayout = std::array<uint32_t, kMaxStreamChannels>;
struct StereoGain { float left = 0, right = 0; };
// The speakers of `mask` in ascending bit order, which is how a positional mask orders its channels.
inline SpeakerLayout speakers_from_mask(uint32_t mask) {
    SpeakerLayout layout{};
    for (size_t channel = 0; channel < layout.size() && mask; ++channel, mask &= mask - 1)
        layout[channel] = mask & (0u - mask);
    return layout;
}
// Android's audio_channel_out_mask_from_count.
inline uint32_t default_speaker_mask(unsigned channels) {
    constexpr uint32_t kMasks[kMaxStreamChannels + 1] = {0, 0x1, 0x3, 0xB, 0x33, 0x37, 0x3F, 0x13F, 0x63F};
    return kMasks[channels < kMaxStreamChannels ? channels : kMaxStreamChannels];
}
// SDL's order (SDL_audio.h, "Channel layouts"), which differs from Android's default for 5 and 7 channels.
inline SpeakerLayout sdl_speakers(unsigned channels) {
    if (channels == 5) return speakers_from_mask(0x3B);   // FL FR LFE BL BR
    if (channels == 7) return speakers_from_mask(0x70F);  // FL FR FC LFE BC SL SR
    return speakers_from_mask(default_speaker_mask(channels));
}
// ALSA's surround order (alsa-lib surround51.conf, surround71.conf) puts the rear pair before centre and LFE.
inline SpeakerLayout alsa_speakers(unsigned channels) {
    if (channels < 5) return {};
    SpeakerLayout layout{0x1, 0x2, 0x10, 0x20, 0x4, 0x8, 0x200, 0x400};
    if (channels == 7) layout[6] = 0x100;  // 6.1: back centre
    return layout;
}
// Gains for each channel of a stream with this layout.
inline std::array<StereoGain, kMaxStreamChannels> stereo_gains(const SpeakerLayout& requested, unsigned channels) {
    constexpr float kMinus3dB = 0.70710678f;
    constexpr uint32_t kLfe = 1u << 3, kLfe2 = 1u << 23;
    // Indexed by speaker bit, as ChannelMix.h's fillChannelMatrix assigns them.
    constexpr float kLeft[26] = {1, 0, kMinus3dB, .5f, kMinus3dB, 0, .6057043f, .2508909f, .5f, kMinus3dB, 0, .3552344f, 1,
                                 kMinus3dB, 0, kMinus3dB, .3543929f, 0, .6057043f, 0, 1, kMinus3dB, 0, 0, kMinus3dB, 0};
    constexpr float kRight[26] = {0, 1, kMinus3dB, .5f, 0, kMinus3dB, .2508909f, .6057043f, .5f, 0, kMinus3dB, .3552344f, 0,
                                  kMinus3dB, 1, 0, .3543929f, kMinus3dB, 0, .6057043f, 0, kMinus3dB, 1, kMinus3dB, 0,
                                  kMinus3dB};
    std::array<StereoGain, kMaxStreamChannels> gains{};
    if (channels == 1) {  // mono is heard at full level on both sides
        gains[0] = {1, 1};
        return gains;
    }
    const SpeakerLayout layout = requested[0] ? requested : speakers_from_mask(default_speaker_mask(channels));
    uint32_t present = 0;
    for (uint32_t speaker : layout) present |= speaker;
    for (size_t channel = 0; channel < gains.size() && channel < channels; ++channel) {
        const uint32_t speaker = layout[channel];
        if (!speaker) continue;
        const int bit = __builtin_ctz(speaker);
        if (bit >= 26) continue;
        gains[channel] = {kLeft[bit], kRight[bit]};
        if (speaker == kLfe && (present & kLfe2)) gains[channel] = {kMinus3dB, 0};  // a pair of LFEs is left and right
    }
    return gains;
}
}  // namespace arm64emu
