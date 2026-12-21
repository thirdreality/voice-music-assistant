#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace tr_afe {

inline constexpr int kSampleRate = 16000;
inline constexpr std::size_t kFrameSamples = 160;
using PcmFrame = std::array<std::int16_t, kFrameSamples>;

enum class SpatialMode { kDelaySum, kMvdr, kAuto };

struct Config {
    SpatialMode mode = SpatialMode::kMvdr;
    bool has_reference = true;
    int reference_gate = 60;  // Mean absolute S16 amplitude of the mono reference.
    int stream_delay_ms = 0;
    float secondary_gain_db = 0.f;
    float secondary_delay_samples = 0.f;  // Positive delays the secondary microphone.
    bool invert_secondary = false;
    bool continuous_reference = false;
    bool linear_wake = false;
    // Common hardware gain on the microphones only, before S16 capture.
    float capture_gain_db = 0.f;
    bool Valid() const noexcept;
};

// Target permits normal learning. During playback only Echo permits a
// background update. DoubleTalk is a conservative guard, not a speech VAD.
enum class Learning { Target, Playback, Echo, DoubleTalk, BadPair, Fixed };

struct Diagnostics {
    bool primary_ok = false;
    bool secondary_ok = false;
    bool player_active = false;  // Playback reported by the player.
    bool render_active = false;  // Signal detected on the loopback.
    bool weights_ready = false;
    bool linear_valid = false;
    int warmup_frames = 0;
    float sum_mix = 0.f;
    float mvdr_mix = 0.f;
    float erle_db = 0.f;
    Learning learning = Learning::Fixed;
};

struct Output {
    PcmFrame wake{};
    PcmFrame speech{};
    PcmFrame reference_mic{};  // Aligned fallback microphone for diagnostics.
    PcmFrame linear_wake{};
    Diagnostics diagnostics{};
    bool playback_active = false;
    bool spatial_active = false;
    float wake_gain = 1.f;
    float speech_gain = 1.f;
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
    // Set cleaned_chime only for an isolated, already cancelled wake
    // cue. Pass its original render for timing. The AEC must not
    // subtract it again. Music and announcements use normal playback.
    // noise_level is 0 for off, 1..4 for the WebRTC suppression levels.
    bool Process(const PcmFrame& primary, const PcmFrame& secondary, const PcmFrame& render,
                 int noise_level, Output& output, int speech_boost_db = 0,
                 bool player_active = false, bool cleaned_chime = false);

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace tr_afe
