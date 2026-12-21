#pragma once

#include "tr_afe/Frontend.h"

namespace tr_afe {

// Automatic gain and peak limiting for one 16 kHz mono capture stream.
// The wake detector and STT have different input levels. Both use the same
// controller and keep their history on the capture thread.
class GainControl {
public:
    enum class Target { kWake, kSpeech, kFarFieldSpeech, kAutoWake };

    explicit GainControl(Target target) noexcept;
    // Capture thread only. Boost is gated by speech detection and playback.
    void SetSpeechBoostDb(int db) noexcept;
    void Reset() noexcept;
    // Evaluate the first denoised frame before updating gain for playback.
    bool NeedsCueProtection(const std::array<float, kFrameSamples>& speech) const noexcept;

    bool HasJoinedSpeech() const noexcept { return chime_floor_ > 0.f; }
    bool HasLateSpeech() const noexcept { return late_voice_frames_ != 0; }

    // Apply to PCM in place, in 10 ms blocks. The return value is the gain
    // at the end of the last block, including peak limiting.
    float Process(std::int16_t* pcm, std::size_t count, bool playback_active) noexcept;
    float Process(const std::array<float, kFrameSamples>& input, bool playback_active,
                  PcmFrame& output, bool cleaned_chime = false, bool cue_render = false) noexcept;

private:
    struct Profile {
        float starting_gain;
        float max_gain;
        float speech_rms;
        float idle_noise_rms;
        float active_noise_rms;
        float voice_gain_floor;
    };

    float SpeechBoost(bool speech, bool playback_active) const noexcept;
    float Update(float rms, float peak, bool playback_active) noexcept;
    template <typename Sample>
    void ProcessBlock(const Sample* input, std::size_t length, float input_scale,
                      bool playback_active, std::int16_t* output, bool cleaned_chime = false,
                      bool cue_render = false) noexcept;

    Profile profile_;
    Target target_;
    std::array<float, 8> noise_blocks_{};
    std::size_t noise_index_ = 0;
    unsigned noise_frames_ = 0;
    unsigned boost_warmup_ = 0;
    unsigned onset_frames_ = 0;
    unsigned hold_frames_ = 0;
    float block_min_ = 1.f;
    float noise_rms_ = 0.f;
    float speech_rms_ = 0.f;
    int boost_db_ = 0;
    float speech_boost_ = 1.f;
    float gain_ = 1.f;
    float unboosted_gain_ = 1.f;
    float applied_gain_ = 1.f;
    float chime_floor_ = 0.f;
    float pending_gain_ = 0.f;
    unsigned resume_frames_ = 0;
    bool in_chime_ = false;
    unsigned cue_quiet_frames_ = 0;
    unsigned late_voice_frames_ = 0;
    float late_voice_limit_ = 0.f;
};

}  // namespace tr_afe
