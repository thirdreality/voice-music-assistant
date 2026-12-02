#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace tr_afe {

inline constexpr int kSampleRate = 16000;
inline constexpr std::size_t kFrameSamples = 160;
using PcmFrame = std::array<std::int16_t, kFrameSamples>;

enum class SpatialMode { kDelaySum, kMvdr };

struct Config {
    SpatialMode mode = SpatialMode::kMvdr;
    bool has_reference = true;
    int reference_gate = 60;  // Mean absolute S16 amplitude of the mono reference.
    int stream_delay_ms = 0;
    float secondary_gain_db = 0.f;
    float secondary_delay_samples = 0.f;  // Positive delays the secondary microphone.
    bool invert_secondary = false;
    float wake_gain_db = 0.f;

    bool Valid() const noexcept;
};

struct SpeechLevels {
    int gain_db = 0;      // Existing microphone gain setting.
    int noise_level = 0;  // 0 = off, 1..4 = WebRTC NS levels.
    int volume_percent = 100;
};

struct Output {
    PcmFrame wake{};
    PcmFrame speech{};
    PcmFrame reference_mic{};  // Time-aligned B path for diagnostics.
    bool playback_active = false;
    bool spatial_active = false;
};

// A single capture thread owns the frontend. All PCM is 16 kHz, with
// synchronous microphones and render reference; no audio devices are opened.
class Frontend {
public:
    explicit Frontend(const Config& config);
    ~Frontend();

    Frontend(const Frontend&) = delete;
    Frontend& operator=(const Frontend&) = delete;

    // Reset on a discontinuity or mute transition before passing new audio.
    bool Reset();
    bool Process(const PcmFrame& primary, const PcmFrame& secondary, const PcmFrame& render,
                 const SpeechLevels& levels, Output& output);

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace tr_afe
