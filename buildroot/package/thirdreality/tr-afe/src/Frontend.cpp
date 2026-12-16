#include "tr_afe/Frontend.h"

#include "Beamformer.h"
#include "tr_afe/GainControl.h"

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
constexpr std::size_t kSuppressionDelaySamples = 64;
constexpr int kAecWarmupFrames = 150;
constexpr int kNearEndHoldFrames = 20;
constexpr int kStableEchoFrames = 30;
constexpr int kStatsIntervalFrames = 25;
constexpr float kNormalCaptureScale = 32.f;
constexpr float kQuietCaptureScale = 256.f;
constexpr float kQuietRenderScale = 64.f;
constexpr std::size_t kCalibrationSamples = 10;

float DbToLinear(float db) {
    return std::pow(10.f, db / 20.f);
}

std::int16_t ToPcm(float value) {
    return static_cast<std::int16_t>(std::lround(
        std::clamp(value * kPcmScale, -kPcmScale, kPcmScale - 1.f)));
}

// AEC3 can leave a narrow-band copy of quiet playback in the linear
// residual. Estimate only the part shared with several delayed versions of
// the original render. No extra capture buffering or learned filter state.
class ResidualEcho {
public:
    void Reset() { filled_ = 0; }

    void Process(const PcmFrame& render, FloatFrame& wake) {
        std::move(history_.begin() + kFrameSamples, history_.end(), history_.begin());
        std::copy(render.begin(), render.end(), history_.end() - kFrameSamples);
        if (filled_ < kDelay + kSpan) {
            filled_ += kFrameSamples;
            return;
        }

        // A single projection leaves correlated harmonics behind. Fit the
        // second pass to the residual, with the same bounded step size.
        std::array<float, kTaps> mean{}, power{};
        FloatFrame estimate{};
        for (int pass = 0; pass < 2; ++pass) {
            FloatFrame correction{};
            for (std::size_t tap = 0; tap < kTaps; ++tap) {
                const float* x = history_.data() + tap * kStride;
                if (pass == 0) {
                    for (std::size_t i = 0; i < kFrameSamples; ++i) mean[tap] += x[i];
                    mean[tap] /= kFrameSamples;
                    // Regularize near the loopback quantization floor (two S16 counts).
                    power[tap] = 4.f * kFrameSamples;
                }
                float dot = 0.f;
                for (std::size_t i = 0; i < kFrameSamples; ++i) {
                    const float sample = x[i] - mean[tap];
                    dot += sample * (wake[i] - estimate[i]);
                    if (pass == 0) power[tap] += sample * sample;
                }
                constexpr float limit = 0.25f / kPcmScale;
                const float gain = std::clamp(dot / power[tap], -limit, limit);
                for (std::size_t i = 0; i < kFrameSamples; ++i) {
                    correction[i] += gain * (x[i] - mean[tap]);
                }
            }
            for (std::size_t i = 0; i < kFrameSamples; ++i) {
                estimate[i] += (1.8f / kTaps) * correction[i];
            }
        }
        // Taper the correction at both edges to avoid clicks between block estimates.
        constexpr std::size_t fade = 8;
        for (std::size_t i = 0; i < kFrameSamples; ++i) {
            const float weight = float(std::min({i, kFrameSamples - 1 - i, fade})) / fade;
            wake[i] -= weight * estimate[i];
        }
    }

private:
    // Beamformer overlap and AEC framing delay, then a 4 ms range of acoustic delays.
    static constexpr std::size_t kDelay = 2 * kFrameSamples + kAecDelaySamples;
    static constexpr std::size_t kTaps = 12;
    static constexpr std::size_t kStride = 6;
    static constexpr std::size_t kSpan = (kTaps - 1) * kStride;
    std::array<float, kDelay + kSpan + kFrameSamples> history_{};
    std::size_t filled_ = 0;
};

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
        } else if (range <= 1) {
            // Quiet far-field speech can peak below 48 S16. Use variation on
            // the other channel to distinguish a dead mic from shared silence.
            const auto [peer_lo, peer_hi] = std::minmax_element(peer.begin(), peer.end());
            const bool flat = *lo != 0 || int(*peer_hi) - int(*peer_lo) >= 8;
            if (flat) bad_ = std::min(3, bad_ + 1);
            else if (bad_ < 3) bad_ = 0;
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

}  // namespace

bool Config::Valid() const noexcept {
    return (mode == SpatialMode::kMvdr || mode == SpatialMode::kDelaySum || mode == SpatialMode::kAuto) &&
           reference_gate >= 1 && reference_gate <= 32768 &&
           stream_delay_ms >= 0 && stream_delay_ms <= 500 &&
           std::abs(secondary_gain_db) <= 18.f &&
           std::abs(secondary_delay_samples) <= 8.f;
}

class Frontend::Impl {
public:
    explicit Impl(const Config& config)
        : config_(config),
          spatial_(config.mode),
          primary_(1.f, std::max(0.f, -config.secondary_delay_samples)),
          secondary_(DbToLinear(config.secondary_gain_db) * (config.invert_secondary ? -1.f : 1.f),
                     std::max(0.f, config.secondary_delay_samples)),
          wake_gain_(config.mode == SpatialMode::kAuto ? GainControl::Target::kAutoWake
                                                       : GainControl::Target::kWake),
          speech_gain_(config.mode == SpatialMode::kAuto ? GainControl::Target::kFarFieldSpeech
                                                         : GainControl::Target::kSpeech) {
        if (config_.has_reference) {
            aec_ = webrtc::AudioProcessingBuilder().Create();
            if (aec_) {
                webrtc::AudioProcessing::Config cfg;
                cfg.pipeline.multi_channel_capture = true;
                cfg.echo_canceller.enabled = true;
                cfg.echo_canceller.export_linear_aec_output =
                    config_.linear_wake || config_.mode != SpatialMode::kDelaySum;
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
        wake_gain_.Reset();
        speech_gain_.Reset();
        dry_history_.fill({});
        residual_echo_.Reset();
        linear_delay_.fill(0.f);
        linear_pos_ = 0;
        linear_mix_ = 0.f;
        dry_pos_ = 0;
        playback_hold_ = reference_hold_ = 0;
        render_frames_ = 0;
        near_hold_ = echo_frames_ = 0;
        erle_db_ = 0.f;
        input_power_ = residual_power_ = 0.f;
        wet_mix_ = 0.f;
        linear_hold_ = 0;
        aec_scale_ = render_scale_ = 1.f;
        headroom_ = {};
        inverse_history_.fill(1.f);
        const bool aec_ok = !aec_ || aec_->Initialize({{stereo_, stereo_, mono_, mono_}}) == 0;
        const bool noise_ok = noise_->Initialize({{mono_, mono_, mono_, mono_}}) == 0;
        return aec_ok && noise_ok;
    }

    bool Process(const PcmFrame& mic_a, const PcmFrame& mic_b, const PcmFrame& render,
                 int noise_level, Output& output, int speech_boost_db, bool player_active) {
        FloatFrame primary, secondary, beam, reference;
        auto& state = output.diagnostics;
        state = {};
        state.primary_ok = primary_health_.Update(mic_a, mic_b);
        state.secondary_ok = secondary_health_.Update(mic_b, mic_a);
        int render_level = 0;
        for (std::size_t i = 0; i < kFrameSamples; ++i) {
            primary[i] = primary_.Process(mic_a[i]);
            secondary[i] = secondary_.Process(mic_b[i]);
            render_level += std::abs(int(render[i]));
        }

        UpdatePlayback(render, render_level, player_active, output);
        FloatFrame speech;
        output.spatial_active = spatial_.Process(primary, secondary, state, beam, reference, &speech);
        if (aec_) {
            if (state.render_active) reference_hold_ = kPlaybackHoldFrames;
            if (!ApplyAec(beam, reference, render, output, speech)) return false;
            if (!state.render_active && reference_hold_ > 0) --reference_hold_;
        } else {
            output.linear_wake.fill(0);
        }
        for (std::size_t i = 0; i < kFrameSamples; ++i) output.reference_mic[i] = ToPcm(reference[i]);
        output.wake_gain = wake_gain_.Process(beam, output.playback_active, output.wake);

        if (!SuppressNoise(speech, noise_level)) return false;
        speech_gain_.SetSpeechBoostDb(speech_boost_db);
        output.speech_gain = speech_gain_.Process(speech, output.playback_active, output.speech);
        return true;
    }

private:
    void UpdatePlayback(const PcmFrame& render, int render_level, bool player_active, Output& output) {
        // A quiet speaker may not cross the standalone render gate. Protect
        // gain and target learning on player activity even with no reference.
        const bool above_gate = aec_ && render_level >= config_.reference_gate * int(kFrameSamples);
        const bool playing = player_active || above_gate;
        if (playing) playback_hold_ = kPlaybackHoldFrames;
        output.playback_active = playback_hold_ > 0;
        if (!playing && playback_hold_ > 0) --playback_hold_;
        auto& state = output.diagnostics;
        state.player_active = player_active;
        state.render_active = above_gate;
        if (player_active && aec_ && !above_gate) {
            const auto [lo, hi] = std::minmax_element(render.begin(), render.end());
            state.render_active = int(*hi) - int(*lo) >= 4;
        }
        state.erle_db = erle_db_;
        state.learning = SelectLearning(state, output.playback_active, above_gate);
    }

    // Echo statistics describe the previous frame. Freeze target learning
    // immediately on playback and keep it frozen through the hangover.
    Learning SelectLearning(const Diagnostics& state, bool playing, bool above_gate) const {
        if (!state.primary_ok || !state.secondary_ok) return Learning::BadPair;
        if (config_.mode == SpatialMode::kDelaySum) return Learning::Fixed;
        if (!playing) return Learning::Target;
        if (near_hold_) return Learning::DoubleTalk;
        if (above_gate && echo_frames_ >= kStableEchoFrames) return Learning::Echo;
        return Learning::Playback;
    }

    bool SuppressNoise(FloatFrame& speech, int noise_level) {
        noise_level = std::clamp(noise_level, 0, 4);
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
        return true;
    }

    float LinearMix(bool quiet) const {
        if (config_.mode != SpatialMode::kAuto) return 0.f;
        // A transient can exhaust headroom. Keep less of the linear
        // signal until capture gain recovers.
        if (quiet) return aec_scale_ < kNormalCaptureScale ? 0.25f : 0.75f;
        // Strong nonlinear suppression during louder playback is a reason
        // to keep linear echo out of the wake detector.
        const float ratio = residual_power_ / (input_power_ + 1e-12f);
        return std::clamp(ratio - 0.075f, 0.f, 0.15f);
    }

    bool QuietPlayback(const Diagnostics& state) const {
        return config_.mode == SpatialMode::kAuto && state.player_active &&
               render_scale_ == kQuietRenderScale;
    }

    void UpdateEchoState(const FloatFrame& beam, FloatFrame& speech, FloatFrame& wake,
                         Output& output) {
        auto& state = output.diagnostics;
        output.linear_wake.fill(0);
        if (!reference_hold_ || !state.primary_ok || !state.secondary_ok) {
            linear_mix_ = 0.f;
            render_frames_ = 0;
            near_hold_ = echo_frames_ = 0;
            input_power_ = residual_power_ = erle_db_ = 0.f;
            return;
        }
        if (!config_.linear_wake && config_.mode == SpatialMode::kDelaySum) return;
        ++render_frames_;
        if (render_frames_ % kStatsIntervalFrames == 0) {
            const auto stats = aec_->GetStatistics(true);
            erle_db_ = stats.echo_return_loss_enhancement.value_or(0.0);
        }

        // Nonlinear suppression can mask near speech. Check the FloatS16
        // linear residual too, even when the extra detector is disabled.
        std::array<FloatFrame, 2> linear{};
        const bool valid = aec_->GetLinearAecOutput(
            rtc::ArrayView<FloatFrame>(linear.data(), linear.size()));
        const bool ready = valid && render_frames_ > kAecWarmupFrames && !linear_hold_;
        state.linear_valid = ready && config_.linear_wake;
        // At low playback levels the nonlinear suppressor can remove distant
        // speech along with echo. Keep part of the linear beam in the main
        // signal, independent of the optional second wake detector.
        const bool quiet = QuietPlayback(state);
        // Keep two more bits of quiet near-end audio when quantizing the
        // independent tap. Only use headroom already reserved by the AEC.
        const float tap_gain = quiet ? std::min(4.f, aec_scale_) : 1.f;
        const float next_mix = ready ? LinearMix(quiet) : 0.f;
        if (!ready) linear_mix_ = 0.f;
        if (linear_hold_) --linear_hold_;
        float input = 0.f, residual = 0.f, linear_power = 0.f;
        for (std::size_t i = 0; i < kFrameSamples; ++i) {
            input += beam[i] * beam[i];
            residual += speech[i] * speech[i];
            const float sample = linear[0][i] / (kPcmScale * aec_scale_);
            const float reference = linear[1][i] / (kPcmScale * aec_scale_);
            linear_power += sample * sample;
            if (config_.mode == SpatialMode::kAuto) {
                // AEC3's linear residual precedes the suppressed audio by
                // one 64-sample block. Match delays before crossfading.
                auto& delayed = linear_delay_[linear_pos_];
                const float mix = linear_mix_ + (next_mix - linear_mix_) * (i + 1) / kFrameSamples;
                wake[i] += mix * (delayed - wake[i]);
                if (quiet) speech[i] = wake[i];
                // Both residuals are time aligned. Share the healthy fallback
                // mic so a steering error cannot erase a weak onset.
                delayed = 0.5f * (sample + reference);
                linear_pos_ = (linear_pos_ + 1) % linear_delay_.size();
            }
            // In Auto, keep the secondary detector independent of beam
            // steering. Channel 1 is the aligned, healthy fallback mic.
            if (state.linear_valid) {
                const bool independent = config_.mode == SpatialMode::kAuto;
                const float tap = independent ? reference : sample;
                output.linear_wake[i] = ToPcm(tap * tap_gain);
            }
        }
        linear_mix_ = next_mix;
        input_power_ += 0.1f * (input - input_power_);
        residual_power_ += 0.1f * (residual - residual_power_);
        // Treat a possible near-end onset or a path change conservatively.
        // Require 200 ms of quiet followed by 300 ms of consistent suppression.
        if (residual > std::max(1e-6f, 0.25f * input_power_) ||
            linear_power > std::max(1e-6f, 0.5f * input_power_)) near_hold_ = kNearEndHoldFrames;
        else if (near_hold_) --near_hold_;
        const bool stable = valid && state.render_active && !near_hold_ && erle_db_ >= 6.f &&
                            input_power_ > 1e-6f && residual_power_ < 0.1f * input_power_;
        echo_frames_ = stable ? std::min(kStableEchoFrames, echo_frames_ + 1) : 0;
    }

    // Both gains change the echo path seen by AEC3. Cut immediately for
    // headroom, but restore only after a sustained period of lower peaks.
    struct Headroom {
        float capture = 0.f;
        int frames = 0;
    };

    void UpdateScales(float peak, float render_peak, const Diagnostics& state) {
        constexpr float quiet_limit = 256.f / kPcmScale;
        const bool quiet = state.player_active && render_peak < quiet_limit;
        if (wet_mix_ == 0.f) {
            aec_scale_ = quiet ? kQuietCaptureScale : kNormalCaptureScale;
            render_scale_ = quiet ? kQuietRenderScale : 1.f;
            headroom_ = {};
        }
        const float previous = aec_scale_;
        const float previous_render = render_scale_;
        while (aec_scale_ > 1.f && peak * aec_scale_ > 0.95f) aec_scale_ *= 0.5f;
        while (render_scale_ > 1.f && render_peak * render_scale_ > 0.95f) render_scale_ *= 0.5f;
        // A regular music stream already clears the AEC noise floor. Keep
        // its gain stable to avoid retraining the filter between syllables.
        const bool cut = aec_scale_ != previous || render_scale_ != previous_render;
        if (cut || !quiet || !state.render_active) {
            headroom_ = {};
        } else {
            headroom_.capture = std::max(headroom_.capture, peak);
            if (++headroom_.frames == kAecWarmupFrames) {
                // Restore in powers of two with at least 6 dB of margin.
                while (aec_scale_ < kQuietCaptureScale && headroom_.capture * aec_scale_ < 0.25f)
                    aec_scale_ *= 2.f;
                render_scale_ = kQuietRenderScale;
                headroom_ = {};
            }
        }
        if (aec_scale_ != previous || render_scale_ != previous_render) {
            // Do not train the beam or feed stale linear samples across a gain step.
            echo_frames_ = 0;
            near_hold_ = kNearEndHoldFrames;
            linear_hold_ = 2;
        }
    }

    bool ApplyAec(FloatFrame& beam, FloatFrame& reference, const PcmFrame& render, Output& output,
                  FloatFrame& speech) {
        const bool active = reference_hold_ > 0;
        FloatFrame render_float{};
        if (active || config_.continuous_reference) {
            for (std::size_t i = 0; i < kFrameSamples; ++i) render_float[i] = render[i] / kPcmScale;
        }
        FloatFrame wet_reference;
        const float* rev_input[] = {render_float.data()};
        float* rev_output[] = {render_float.data()};
        // Keep low-level loopback and capture above AEC3's internal noise
        // floor. Both microphones share a scale. Only capture needs to be
        // converted back to the original level after the AEC framing delay.
        FloatFrame scaled_beam, scaled_reference;
        // During render the two branches are identical. Keep the speech
        // input during idle too, so the AEC overlap does not lose weak speech.
        const float* input[] = {speech.data(), reference.data()};
        if (config_.mode == SpatialMode::kAuto && active) {
            float peak = 0.f, render_peak = 0.f;
            for (std::size_t i = 0; i < kFrameSamples; ++i) {
                peak = std::max({peak, std::abs(beam[i]), std::abs(reference[i])});
                render_peak = std::max(render_peak, std::abs(render_float[i]));
            }
            UpdateScales(peak, render_peak, output.diagnostics);
            for (std::size_t i = 0; i < kFrameSamples; ++i) {
                render_float[i] *= render_scale_;
                scaled_beam[i] = beam[i] * aec_scale_;
                scaled_reference[i] = reference[i] * aec_scale_;
            }
            input[0] = scaled_beam.data();
            input[1] = scaled_reference.data();
        } else {
            aec_scale_ = 1.f;
        }
        float* wet[] = {speech.data(), wet_reference.data()};
        if (aec_->ProcessReverseStream(rev_input, mono_, mono_, rev_output) != 0 ||
            aec_->set_stream_delay_ms(config_.stream_delay_ms) != 0 ||
            aec_->ProcessStream(input, stereo_, stereo_, wet) != 0) return false;

        for (std::size_t i = 0; i < kFrameSamples; ++i) {
            if (!std::isfinite(speech[i]) || !std::isfinite(wet_reference[i])) return false;
            auto& inverse = inverse_history_[(dry_pos_ + i) % kAecDelaySamples];
            speech[i] *= inverse;
            wet_reference[i] *= inverse;
            inverse = 1.f / aec_scale_;
        }
        FloatFrame wake = speech;
        UpdateEchoState(beam, speech, wake, output);
        const float next = active ? 1.f : 0.f;
        for (std::size_t i = 0; i < kFrameSamples; ++i) {
            const auto dry = dry_history_[dry_pos_];
            dry_history_[dry_pos_] = {beam[i], reference[i]};
            dry_pos_ = (dry_pos_ + 1) % dry_history_.size();
            const float t = float(i + 1) / kFrameSamples;
            const float mix = wet_mix_ + t * (next - wet_mix_);
            beam[i] = dry[0] + mix * (wake[i] - dry[0]);
            reference[i] = dry[1] + mix * (wet_reference[i] - dry[1]);
        }
        if (linear_mix_ > 0.f && output.diagnostics.render_active) {
            residual_echo_.Process(render, beam);
            // Only quiet playback shares the same linear mix on both paths.
            // Apply half the correction to speech to preserve weak phonemes
            // that briefly correlate with the render.
            if (QuietPlayback(output.diagnostics)) {
                for (std::size_t i = 0; i < kFrameSamples; ++i) {
                    speech[i] += 0.5f * (beam[i] - speech[i]);
                }
            }
        } else {
            residual_echo_.Reset();
        }
        wet_mix_ = next;
        return true;
    }

    Config config_;
    Beamformer spatial_;
    CalibratedMic primary_;
    CalibratedMic secondary_;
    MicHealth primary_health_, secondary_health_;
    GainControl wake_gain_;
    GainControl speech_gain_;
    webrtc::StreamConfig mono_{kSampleRate, 1};
    webrtc::StreamConfig stereo_{kSampleRate, 2};
    rtc::scoped_refptr<webrtc::AudioProcessing> aec_, noise_;
    std::array<std::array<float, 2>, kAecDelaySamples> dry_history_{};
    std::size_t dry_pos_ = 0;
    int playback_hold_ = 0, reference_hold_ = 0;
    std::uint64_t render_frames_ = 0;
    int near_hold_ = 0, echo_frames_ = 0;
    float erle_db_ = 0.f, input_power_ = 0.f, residual_power_ = 0.f;
    int noise_level_ = -1;
    float wet_mix_ = 0.f;
    ResidualEcho residual_echo_;
    float linear_mix_ = 0.f;
    std::array<float, kSuppressionDelaySamples> linear_delay_{};
    std::size_t linear_pos_ = 0;
    Headroom headroom_{};
    float aec_scale_ = 1.f, render_scale_ = 1.f;
    int linear_hold_ = 0;
    std::array<float, kAecDelaySamples> inverse_history_{};
};

Frontend::Frontend(const Config& config) {
    if (!config.Valid()) throw std::invalid_argument("invalid dual-mic AFE config");
    impl_ = std::make_unique<Impl>(config);
}

Frontend::~Frontend() = default;

bool Frontend::Reset() { return impl_->Reset(); }

bool Frontend::Process(const PcmFrame& primary, const PcmFrame& secondary, const PcmFrame& render,
                       int noise_level, Output& output, int speech_boost_db, bool player_active) {
    return impl_->Process(primary, secondary, render, noise_level, output, speech_boost_db, player_active);
}

}  // namespace tr_afe
