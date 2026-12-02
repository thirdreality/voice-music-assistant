#include "tr_afe/Frontend.h"

#include "Beamformer.h"

#include <modules/audio_processing/include/audio_processing.h>

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace tr_afe {
namespace {

constexpr float kPcmScale = 32768.f;
constexpr int kPlaybackHoldFrames = 30;
// At 16 kHz the WebRTC 1.3 AEC3 framer and suppression overlap each add 64 samples.
constexpr std::size_t kAecDelaySamples = 128;
constexpr std::size_t kCalibrationSamples = 10;

float DbToLinear(float db) {
    return std::pow(10.f, db / 20.f);
}

std::int16_t ToPcm(float value) {
    return static_cast<std::int16_t>(std::lround(
        std::clamp(value * kPcmScale, -kPcmScale, kPcmScale - 1.f)));
}

class HighPass {
public:
    float Process(float value) {
        // 80 Hz second-order Butterworth at 16 kHz.
        constexpr float b0 = 0.97803048f;
        constexpr float b1 = -1.95606096f;
        constexpr float a1 = -1.95557824f;
        constexpr float a2 = 0.95654368f;
        const float out = b0 * value + z1_;
        z1_ = b1 * value - a1 * out + z2_;
        z2_ = b0 * value - a2 * out;
        return out;
    }

private:
    float z1_ = 0.f;
    float z2_ = 0.f;
};

class MicHealth {
public:
    bool Update(const PcmFrame& mic, const PcmFrame& peer) {
        const auto [lo, hi] = std::minmax_element(mic.begin(), mic.end());
        const int range = int(*hi) - int(*lo);
        const auto faults = std::count_if(mic.begin(), mic.end(), [](int16_t s) {
            return std::abs(int(s)) >= 32760;
        });
        if (faults > 16) {
            bad_ = 3;
        } else if (range <= 1 && (*lo != 0 || std::any_of(peer.begin(), peer.end(), [](int16_t s) {
                       return std::abs(int(s)) >= 48;
                   }))) {
            bad_ = std::min(3, bad_ + 1);
        } else {
            bad_ = 0;
        }
        return bad_ < 3;
    }

private:
    int bad_ = 0;
};

class CalibratedMic {
public:
    CalibratedMic(float gain, float delay)
        : gain_(gain), delay_(static_cast<std::size_t>(delay)), fraction_(delay - delay_) {}

    void Reset() {
        history_.fill(0.f);
        position_ = 0;
        high_pass_ = {};
    }

    float Process(int16_t pcm) {
        history_[position_] = gain_ * high_pass_.Process(pcm / kPcmScale);
        const std::size_t recent = (position_ + history_.size() - delay_) % history_.size();
        const std::size_t older = (recent + history_.size() - 1) % history_.size();
        position_ = (position_ + 1) % history_.size();
        return history_[recent] + fraction_ * (history_[older] - history_[recent]);
    }

private:
    float gain_;
    std::size_t delay_;
    float fraction_;
    HighPass high_pass_;
    std::array<float, kCalibrationSamples> history_{};
    std::size_t position_ = 0;
};

class Limiter {
public:
    void Write(const FloatFrame& input, float gain, PcmFrame& output) {
        float peak = 0.f;
        for (const float value : input) peak = std::max(peak, std::abs(value));
        const float limit = 0.95f / std::max(0.95f, gain * peak);
        // Detect peaks before emitting the frame. Release gradually between frames.
        const float start = std::min(scale_, limit);
        scale_ = std::min(limit, start + 0.08f * (1.f - start));
        for (std::size_t i = 0; i < input.size(); ++i) {
            const float t = float(i + 1) / input.size();
            output[i] = ToPcm(input[i] * gain * (start + t * (scale_ - start)));
        }
    }

private:
    float scale_ = 1.f;
};

}  // namespace

bool Config::Valid() const noexcept {
    return (mode == SpatialMode::kMvdr || mode == SpatialMode::kDelaySum) &&
           reference_gate >= 1 && reference_gate <= 32768 &&
           stream_delay_ms >= 0 && stream_delay_ms <= 500 &&
           std::abs(secondary_gain_db) <= 18.f &&
           std::abs(secondary_delay_samples) <= 8.f &&
           wake_gain_db >= 0.f && wake_gain_db <= 24.f;
}

class Frontend::Impl {
public:
    explicit Impl(const Config& config)
        : config_(config),
          spatial_(config.mode),
          primary_(1.f, std::max(0.f, -config.secondary_delay_samples)),
          secondary_(DbToLinear(config.secondary_gain_db) * (config.invert_secondary ? -1.f : 1.f),
                     std::max(0.f, config.secondary_delay_samples)),
          wake_gain_(DbToLinear(config.wake_gain_db)) {
        if (config_.has_reference) {
            aec_ = webrtc::AudioProcessingBuilder().Create();
            if (aec_) {
                webrtc::AudioProcessing::Config cfg;
                cfg.pipeline.multi_channel_capture = true;
                cfg.echo_canceller.enabled = true;
                cfg.echo_canceller.enforce_high_pass_filtering = false;  // Per-mic HPF above.
                aec_->ApplyConfig(cfg);
            }
        }
        noise_ = webrtc::AudioProcessingBuilder().Create();
        if (!noise_ || (config_.has_reference && !aec_) || !Reset()) {
            throw std::runtime_error("could not initialize WebRTC for dual-mic AFE");
        }
    }

    bool Reset() {
        spatial_.Reset();
        primary_.Reset();
        secondary_.Reset();
        primary_health_ = {};
        secondary_health_ = {};
        wake_limiter_ = {};
        speech_limiter_ = {};
        dry_history_.fill({});
        dry_pos_ = 0;
        hold_ = 0;
        wet_mix_ = 0.f;
        const bool aec_ok = !aec_ || aec_->Initialize({{stereo_, stereo_, mono_, mono_}}) == 0;
        const bool noise_ok = noise_->Initialize({{mono_, mono_, mono_, mono_}}) == 0;
        return aec_ok && noise_ok;
    }

    bool Process(const PcmFrame& mic_a, const PcmFrame& mic_b, const PcmFrame& render,
                 const SpeechLevels& levels, Output& output) {
        FloatFrame primary, secondary, beam, reference;
        const bool primary_ok = primary_health_.Update(mic_a, mic_b);
        const bool secondary_ok = secondary_health_.Update(mic_b, mic_a);
        int render_level = 0;
        for (std::size_t i = 0; i < kFrameSamples; ++i) {
            primary[i] = primary_.Process(mic_a[i]);
            secondary[i] = secondary_.Process(mic_b[i]);
            render_level += std::abs(int(render[i]));
        }

        const bool above_gate = aec_ && render_level >= config_.reference_gate * int(kFrameSamples);
        if (above_gate) hold_ = kPlaybackHoldFrames;
        output.playback_active = hold_ > 0;
        if (!above_gate && hold_ > 0) --hold_;
        output.spatial_active = spatial_.Process(primary, secondary, output.playback_active,
                                                primary_ok && secondary_ok, primary_ok || !secondary_ok,
                                                beam, reference);
        FloatFrame speech = beam;
        if (aec_ && !ApplyAec(beam, reference, render, output.playback_active, speech)) return false;
        for (std::size_t i = 0; i < kFrameSamples; ++i) output.reference_mic[i] = ToPcm(reference[i]);
        wake_limiter_.Write(beam, wake_gain_, output.wake);

        const int noise_level = std::clamp(levels.noise_level, 0, 4);
        if (noise_level != noise_level_) {
            webrtc::AudioProcessing::Config cfg;
            cfg.noise_suppression.enabled = noise_level > 0;
            if (noise_level > 0) {
                using Level = webrtc::AudioProcessing::Config::NoiseSuppression::Level;
                cfg.noise_suppression.level = static_cast<Level>(noise_level - 1);
            }
            noise_->ApplyConfig(cfg);
            noise_level_ = noise_level;
        }
        if (noise_level > 0) {
            const float* input[] = {speech.data()};
            float* dest[] = {speech.data()};
            if (noise_->ProcessStream(input, mono_, mono_, dest) != 0) return false;
        }
        const float gain = DbToLinear(float(std::clamp(levels.gain_db, 0, 31))) *
                           std::clamp(levels.volume_percent, 1, 4000) / 100.f;
        speech_limiter_.Write(speech, gain, output.speech);
        return true;
    }

private:
    bool ApplyAec(FloatFrame& beam, FloatFrame& reference, const PcmFrame& render, bool active,
                  FloatFrame& speech) {
        FloatFrame render_float{};
        if (active) {
            for (std::size_t i = 0; i < kFrameSamples; ++i) render_float[i] = render[i] / kPcmScale;
        }
        FloatFrame wet_reference;
        const float* rev_input[] = {render_float.data()};
        float* rev_output[] = {render_float.data()};
        const float* input[] = {beam.data(), reference.data()};
        float* wet[] = {speech.data(), wet_reference.data()};
        if (aec_->ProcessReverseStream(rev_input, mono_, mono_, rev_output) != 0 ||
            aec_->set_stream_delay_ms(config_.stream_delay_ms) != 0 ||
            aec_->ProcessStream(input, stereo_, stereo_, wet) != 0) return false;

        const float next = active ? 1.f : 0.f;
        for (std::size_t i = 0; i < kFrameSamples; ++i) {
            const auto dry = dry_history_[dry_pos_];
            dry_history_[dry_pos_] = {beam[i], reference[i]};
            dry_pos_ = (dry_pos_ + 1) % dry_history_.size();
            const float t = float(i + 1) / kFrameSamples;
            const float mix = wet_mix_ + t * (next - wet_mix_);
            beam[i] = dry[0] + mix * (speech[i] - dry[0]);
            reference[i] = dry[1] + mix * (wet_reference[i] - dry[1]);
        }
        wet_mix_ = next;
        return true;
    }

    Config config_;
    Beamformer spatial_;
    CalibratedMic primary_;
    CalibratedMic secondary_;
    MicHealth primary_health_, secondary_health_;
    Limiter wake_limiter_, speech_limiter_;
    float wake_gain_;
    webrtc::StreamConfig mono_{kSampleRate, 1};
    webrtc::StreamConfig stereo_{kSampleRate, 2};
    rtc::scoped_refptr<webrtc::AudioProcessing> aec_, noise_;
    std::array<std::array<float, 2>, kAecDelaySamples> dry_history_{};
    std::size_t dry_pos_ = 0;
    int hold_ = 0;
    int noise_level_ = -1;
    float wet_mix_ = 0.f;
};

Frontend::Frontend(const Config& config) {
    if (!config.Valid()) throw std::invalid_argument("invalid dual-mic AFE config");
    impl_ = std::make_unique<Impl>(config);
}

Frontend::~Frontend() = default;

bool Frontend::Reset() { return impl_->Reset(); }

bool Frontend::Process(const PcmFrame& primary, const PcmFrame& secondary, const PcmFrame& render,
                       const SpeechLevels& levels, Output& output) {
    return impl_->Process(primary, secondary, render, levels, output);
}

}  // namespace tr_afe
