#include "tr_afe/Frontend.h"

#include "Beamformer.h"
#include "SpeechDynamics.h"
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
// WebRTC NS uses a 256-sample FFT with a 160-sample hop at 16 kHz.
constexpr std::size_t kNoiseDelay = 256 - kFrameSamples;
constexpr unsigned kCueAttackFrames = 25;  // 250 ms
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

// AEC3 can suppress a whole syllable after a brief near-end onset over
// steady, low-frequency playback. Only the speech path can use this hold.
class PlaybackSpeech {
public:
    void Observe(const PcmFrame& render, bool active) {
        if (!active) {
            *this = {};
            return;
        }
        float power = 0.f, edges = 0.f;
        for (std::size_t i = 1; i < render.size(); ++i) {
            const float delta = render[i] - render[i - 1];
            edges += delta * delta;
            power += float(render[i]) * render[i];
        }
        // First-difference energy rises with frequency. Exclude broadband
        // playback and level steps that can invalidate the echo estimate.
        // Require a factor of two below the speech-detail threshold.
        if (edges < 0.03f * power && power > 0.15f * average_ && power < 6.f * average_)
            stable_ = std::min(stable_ + 1, kHold);
        else
            stable_ = hold_ = 0;
        average_ += 0.1f * (power - average_);
    }

    bool Recover(const FloatFrame& linear, float power, float residual, float dot) {
        if (stable_ < kHold) return false;
        constexpr float unit = kFrameSamples / (kPcmScale * kPcmScale);
        // Require energy and positive agreement in both AEC outputs,
        // plus higher-frequency detail in the aligned linear residual.
        if (power > 9.f * unit && residual > 3.24f * unit &&
            residual > 0.003f * power && dot > 0.f) {
            float edges = 0.f;
            for (std::size_t i = 1; i < linear.size(); ++i) {
                const float delta = linear[i] - linear[i - 1];
                edges += delta * delta;
            }
            if (edges > 0.06f * power) hold_ = kHold;
        }
        if (!hold_) return false;
        --hold_;
        return true;
    }

    void Cancel() { hold_ = 0; }

private:
    static constexpr int kHold = 25;  // 250 ms at 10 ms per frame
    float average_ = 0.f;
    int stable_ = 0;
    int hold_ = 0;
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
           capture_gain_db >= 0.f && capture_gain_db <= 24.f &&
           std::abs(secondary_gain_db) <= 18.f &&
           std::abs(secondary_delay_samples) <= 8.f;
}

class Frontend::Impl {
public:
    explicit Impl(const Config& config)
        : config_(config),
          spatial_(config.mode),
          primary_(DbToLinear(-config.capture_gain_db), std::max(0.f, -config.secondary_delay_samples)),
          secondary_(DbToLinear(config.secondary_gain_db - config.capture_gain_db) * (config.invert_secondary ? -1.f : 1.f),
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
        dynamics_ = {};
        chime_hold_ = false;
        cue_frames_ = 0;
        dry_mix_ = 0.f;
        noise_history_.fill(0.f);
        dry_history_.fill({});
        playback_speech_ = {};
        residual_echo_.Reset();
        linear_delay_.fill(0.f);
        linear_pos_ = 0;
        speech_mix_ = linear_mix_ = 0.f;
        dry_pos_ = 0;
        skipped_ = 0;
        history_ = {};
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

    bool Process(const PcmFrame& mic_a, const PcmFrame& mic_b, const PcmFrame& loopback,
                 int noise_level, Output& output, int speech_boost_db, bool player_active, bool cleaned_chime) {
        // Player state can precede the DAC by hundreds of milliseconds.
        // Preserve the real onset for speech gain, but feed the same silence
        // to the spatial processor and AEC as for a pre-cancelled cue.
        static constexpr PcmFrame silence{};
        const bool isolated = cleaned_chime && player_active;
        const auto& render = isolated ? silence : loopback;
        const bool cue_render = isolated && std::any_of(loopback.begin(), loopback.end(),
            [](std::int16_t x) { return std::abs(int(x)) >= 16; });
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
        playback_speech_.Observe(render, state.render_active && state.player_active &&
                                 config_.mode == SpatialMode::kAuto && !cleaned_chime);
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

        // Only protect speech already in progress at the start of an
        // isolated, echo-cleaned cue. Leave music and wake processing unchanged.
        const bool cue = cleaned_chime && player_active && !state.render_active &&
                         config_.mode == SpatialMode::kAuto;
        const bool late = speech_gain_.HasLateSpeech() && (cue || !output.playback_active);
        // Once the attack guard ends, protect weak consonants only for
        // confirmed near-end speech and outside the loud part of the cue.
        const bool joined = cue && !cue_render && speech_gain_.HasJoinedSpeech();
        FloatFrame before_ns;
        if (!SuppressNoise(speech, noise_level, cue, late, joined, before_ns)) return false;
        speech_gain_.SetSpeechBoostDb(speech_boost_db);
        // Keep the cue limit through the playback hangover. Switching
        // back to the music limit here would cut the middle of a word.
        if (player_active || state.render_active || !output.playback_active)
            chime_hold_ = cleaned_chime && player_active && !state.render_active;
        output.speech_gain = speech_gain_.Process(speech, output.playback_active, output.speech, chime_hold_, cue_render);
        if (config_.mode == SpatialMode::kAuto && noise_level > 0)
            dynamics_.Process(output, before_ns, chime_hold_, cue_render);
        else
            dynamics_ = {};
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

    bool SuppressNoise(FloatFrame& speech, int noise_level, bool cue, bool late, bool joined,
                       FloatFrame& before_ns) {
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
            cue_frames_ = 0;
            noise_history_.fill(0.f);
            dry_mix_ = 0.f;
        }
        if (noise_level > 0) {
            // Keep NS running so its overlap and noise estimate stay warm.
            const auto clean = speech;
            const float* input[] = {speech.data()};
            float* dest[] = {speech.data()};
            if (noise_->ProcessStream(input, mono_, mono_, dest) != 0) return false;
            // Align the post-AEC signal once for both detail recovery and gain control.
            std::copy(noise_history_.begin(), noise_history_.end(), before_ns.begin());
            std::copy_n(clean.begin(), kFrameSamples - kNoiseDelay, before_ns.begin() + kNoiseDelay);
            if (!cue) {
                cue_frames_ = 0;
            } else if (!cue_frames_ && !speech_gain_.NeedsCueProtection(speech)) {
                cue_frames_ = kCueAttackFrames;
            }
            const bool protect = cue && cue_frames_ < kCueAttackFrames;
            if (protect) ++cue_frames_;
            // In a quiet room (background < 3 S16 counts), WebRTC NS has no
            // steady noise to remove and only smears unvoiced consonants.
            // Preserve the clean signal smoothly while keeping NS warm for
            // sudden room noise (TV/fan/music).
            const bool quiet_preserve = config_.mode == SpatialMode::kAuto &&
                                        spatial_.QuietRoom() && !cue && !late;
            float target = quiet_preserve ? 1.0f : (protect ? 0.7f : 0.f);
            const bool filtered = noise_level <= 2 && !cue && !late && spatial_.FilteredLowNoise();
            // Spatial learning is frozen during playback. The gain
            // controller can still distinguish joined and late speech.
            if (filtered || spatial_.HasSharedVoice() || late || joined) {
                // Limit deep suppression of weak, correlated speech. Compare
                // matching samples across the WebRTC overlap delay.
                float before = 0.f, after = 0.f;
                float edge_in = 0.f, edge_out = 0.f;
                float prev = noise_history_[0];
                for (std::size_t i = 0; i < kFrameSamples; ++i) {
                    const float aligned = before_ns[i];
                    before += aligned * aligned;
                    after += speech[i] * speech[i];
                    if (i) {
                        const float d = aligned - prev;
                        const float e = speech[i] - speech[i - 1];
                        edge_in += d * d;
                        edge_out += e * e;
                    }
                    prev = aligned;
                }
                // A settled spatial filter can already remove a quiet
                // directional background. Protect consonants in proportion
                // to the high-frequency content of the aligned AEC output,
                // while leaving steady low-frequency noise to the denoiser.
                if (filtered && before > 0.f)
                    target = std::max(target, std::clamp(edge_in / before - 0.05f, 0.f, 0.5f));
                constexpr float weak = 32.f / kPcmScale;
                if (before > 0.f && before < weak * weak * kFrameSamples) {
                    if (spatial_.HasSharedVoice())
                        target = std::max(target, std::clamp(0.6f - std::sqrt(after / before), 0.f, 0.35f));
                    // A low vowel can dominate RMS while NS removes the
                    // consonant above it. Check first differences separately,
                    // excluding broadband bursts and nearly constant input.
                    // A held gain can outlast the final syllable. Don't
                    // mix the room noise back into the quiet cue tail.
                    constexpr float quiet = 2.f / kPcmScale;
                    const bool cue_speech = late || (joined && after > quiet * quiet * kFrameSamples);
                    if ((spatial_.HasSharedDetail() || cue_speech) &&
                        edge_in > 0.01f * before && edge_in < before) {
                        const float floor = cue_speech ? 0.7f : 0.5f;
                        const float detail = std::clamp(floor - std::sqrt(edge_out / edge_in), 0.f, 0.2f);
                        target = std::max(target, detail);
                    }
                }
            }
            if (target > 0.f || dry_mix_ > 0.f) {
                for (std::size_t i = 0; i < kFrameSamples; ++i) {
                    const float aligned = before_ns[i];
                    const float mix = dry_mix_ + (target - dry_mix_) * (i + 1) / kFrameSamples;
                    speech[i] += mix * (aligned - speech[i]);
                }
            }
            dry_mix_ = target;
            std::copy_n(clean.end() - kNoiseDelay, kNoiseDelay, noise_history_.begin());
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
            playback_speech_.Cancel();
            speech_mix_ = linear_mix_ = 0.f;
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
        FloatFrame aligned;
        float power = 0.f, dot = 0.f;
        const bool recover = ready && !quiet && state.player_active && state.render_active &&
                             config_.mode == SpatialMode::kAuto;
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
                if (recover) {
                    aligned[i] = delayed;
                    power += delayed * delayed;
                    dot += delayed * speech[i];
                }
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
        // The nonlinear suppressor can erase speech along with loud music.
        // Require the two AEC outputs to agree on a near-end onset. Keep
        // the original residual for echo learning and both wake streams.
        if (recover) {
            constexpr float floor = 3.f / kPcmScale;
            const bool onset = residual > kFrameSamples * floor * floor &&
                               residual > 0.01f * power && power > residual &&
                               dot > 0.f && dot * dot > 0.16f * power * residual;
            // Release through weak consonants (about 330 ms time constant).
            // Limit the contribution if nonlinear suppression takes over.
            const float target = onset ? 0.75f : speech_mix_ * 0.97f;
            const float mix = playback_speech_.Recover(aligned, power, residual, dot)
                ? 1.f : std::min(target, 3.f * std::sqrt(residual / (power + 1e-12f)));
            for (std::size_t i = 0; i < kFrameSamples; ++i) {
                const float gain = speech_mix_ + (mix - speech_mix_) * (i + 1) / kFrameSamples;
                speech[i] += gain * (aligned[i] - speech[i]);
            }
            speech_mix_ = mix;
        } else {
            playback_speech_.Cancel();
            speech_mix_ = 0.f;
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

    bool RunAec(FloatFrame& render, const float* const* input, float* const* wet) {
        const float* reverse[] = {render.data()};
        float* output[] = {render.data()};
        return aec_->ProcessReverseStream(reverse, mono_, mono_, output) == 0 &&
               aec_->set_stream_delay_ms(config_.stream_delay_ms) == 0 &&
               aec_->ProcessStream(input, stereo_, stereo_, wet) == 0;
    }

    // No reference is sent to AEC3 while idle. Keep its 128-sample
    // latency on all three paths, including the independent speech mix.
    void DelayIdle(FloatFrame& beam, FloatFrame& reference, FloatFrame& speech, Output& output) {
        output.linear_wake.fill(0);
        history_[1] = history_[0];
        history_[0] = {speech, reference};
        for (std::size_t i = 0; i < kFrameSamples; ++i) {
            auto& dry = dry_history_[dry_pos_];
            std::swap(beam[i], dry[0]);
            std::swap(reference[i], dry[1]);
            std::swap(speech[i], dry[2]);
            dry_pos_ = (dry_pos_ + 1) % dry_history_.size();
        }
        // A 160-sample frame spans 2.5 AEC3 blocks. Resume on the
        // same block phase by omitting an even number of frames.
        skipped_ = skipped_ == 1 ? 2 : 1;
    }

    bool ApplyAec(FloatFrame& beam, FloatFrame& reference, const PcmFrame& render, Output& output,
                  FloatFrame& speech) {
        const bool active = reference_hold_ > 0;
        // A loud close arrival can precede render. Reopen AEC3 early
        // so its input level has settled before the first reference.
        constexpr float quiet_peak = 128.f / kPcmScale;
        if (!active && wet_mix_ == 0.f && spatial_.QuietRoom() &&
            !config_.continuous_reference &&
            std::none_of(speech.begin(), speech.end(),
                         [](float x) { return std::abs(x) >= quiet_peak; })) {
            DelayIdle(beam, reference, speech, output);
            return true;
        }
        FloatFrame render_float{};
        while (skipped_) {
            FloatFrame discard_a, discard_b;
            const auto& frame = history_[--skipped_];
            const float* prior[] = {frame.speech.data(), frame.reference.data()};
            float* discard[] = {discard_a.data(), discard_b.data()};
            if (!RunAec(render_float, prior, discard)) return false;
        }
        // Also retain the last full frame before entering the idle path.
        if (!active) history_[0] = {speech, reference};
        if (active || config_.continuous_reference) {
            for (std::size_t i = 0; i < kFrameSamples; ++i) render_float[i] = render[i] / kPcmScale;
        }
        FloatFrame wet_reference;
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
        const FloatFrame dry_speech_in = speech;
        float* wet[] = {speech.data(), wet_reference.data()};
        if (!RunAec(render_float, input, wet)) return false;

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
            dry_history_[dry_pos_] = {beam[i], reference[i], dry_speech_in[i]};
            dry_pos_ = (dry_pos_ + 1) % dry_history_.size();
            const float t = float(i + 1) / kFrameSamples;
            const float mix = wet_mix_ + t * (next - wet_mix_);
            beam[i] = dry[0] + mix * (wake[i] - dry[0]);
            reference[i] = dry[1] + mix * (wet_reference[i] - dry[1]);
            if (config_.mode == SpatialMode::kAuto) {
                speech[i] = dry[2] + mix * (speech[i] - dry[2]);
            }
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
    SpeechDynamics dynamics_;
    bool chime_hold_ = false;
    unsigned cue_frames_ = 0;
    float dry_mix_ = 0.f;
    std::array<float, kNoiseDelay> noise_history_{};
    webrtc::StreamConfig mono_{kSampleRate, 1};
    webrtc::StreamConfig stereo_{kSampleRate, 2};
    rtc::scoped_refptr<webrtc::AudioProcessing> aec_, noise_;
    std::array<std::array<float, 3>, kAecDelaySamples> dry_history_{};
    std::size_t dry_pos_ = 0;
    struct Capture {
        FloatFrame speech, reference;
    };
    std::array<Capture, 2> history_{};
    unsigned skipped_ = 0;
    int playback_hold_ = 0, reference_hold_ = 0;
    std::uint64_t render_frames_ = 0;
    int near_hold_ = 0, echo_frames_ = 0;
    float erle_db_ = 0.f, input_power_ = 0.f, residual_power_ = 0.f;
    int noise_level_ = -1;
    float wet_mix_ = 0.f;
    PlaybackSpeech playback_speech_;
    ResidualEcho residual_echo_;
    float speech_mix_ = 0.f;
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
                       int noise_level, Output& output, int speech_boost_db, bool player_active, bool cleaned_chime) {
    return impl_->Process(primary, secondary, render, noise_level, output, speech_boost_db,
                          player_active, cleaned_chime);
}

}  // namespace tr_afe
