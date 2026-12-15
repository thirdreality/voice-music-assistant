#pragma once

#include <algorithm>
#include <array>
#include <cstdlib>

#include "audio/PcmRingBuffer.h"
#include "state/Preferences.h"

namespace lva::audio {

// Core selects a channel after the device requests the turn. A single static
// multiplier must leave headroom on both. Never wait for PCM or replay a turn.
inline float HaAudioGain(const state::Preferences& prefs, const PcmRingBuffer& ring,
                         bool playback) {
    if (prefs.ha_audio_gain_mode == "Standard" || playback) return 1.f;
    if (prefs.ha_audio_gain_mode == "Manual")
        return static_cast<float>(prefs.ha_audio_multiplier);
    if (prefs.ha_audio_gain_mode != "Auto" || prefs.speech_boost_db != 0) return 1.f;

    constexpr std::size_t frames = 160;  // 10 ms at 16 kHz
    std::array<std::int16_t, frames * 2> pcm;
    const auto channels = ring.ChannelCount();
    const auto stride = frames * channels;
    const auto available = ring.Size();
    const auto start = available > stride * 150 ? available - stride * 150 : 0;
    double min_power = 32768. * 32768., max_power = 0;
    int peak = 0;
    unsigned voiced = 0;
    for (auto offset = start; offset < available; offset += stride) {
        const auto n = ring.Peek(pcm.data(), std::min(stride, available - offset), offset);
        double sum = 0, power = 0;
        for (std::size_t i = 0; i < n; ++i) {
            peak = std::max(peak, std::abs(static_cast<int>(pcm[i])));
            if (i % channels == 0) {
                const double x = pcm[i];
                sum += x;
                power += x * x;
            }
        }
        if (n != stride) break;
        const double mean = sum / frames;
        const double variance = std::max(0., power / frames - mean * mean);
        min_power = std::min(min_power, variance);
        max_power = std::max(max_power, variance);
        if (variance >= 128 * 128) ++voiced;
    }
    // Reject silence, short impulses and steady noise. Leave ~3 dB of peak
    // headroom in the observed window. Later speech can still be louder.
    if (voiced < 6 || max_power < 6.25 * min_power || !peak) return 1.f;
    // Use the same 0.05 steps as the HA controls.
    for (int step = 40; step > 20; --step) {
        const float factor = step / 20.f;
        if (factor <= static_cast<float>(prefs.ha_auto_gain_limit) &&
            factor * peak <= 23000 && factor * factor * max_power <= 2400 * 2400)
            return factor;
    }
    return 1.f;
}

}  // namespace lva::audio
