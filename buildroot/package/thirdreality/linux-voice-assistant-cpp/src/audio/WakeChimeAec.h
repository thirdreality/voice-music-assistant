#pragma once

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>

#include <tr_afe/Frontend.h>

namespace lva::audio {

// The wake cue can finish before a cold AEC3 has converged. During this
// isolated cue, subtract only a linear prediction from the hardware loopback.
// Fit the current 10 ms frame too, so the first syllable needs no lookahead.
// Capture-thread only. Never reuse a fit across cues or discontinuities.
class WakeChimeAec {
public:
    static constexpr int kFrame = tr_afe::kFrameSamples;

    // The reference bypasses PDM gain. Compare powers at the same
    // calibration point, without rounding the amplified mics back to S16.
    explicit WakeChimeAec(float capture_gain_db = 0.f)
        : dominance_(kDominance * std::pow(10.f, -capture_gain_db / 10.f)) {}

    // While the player is queued, collect only the last 80 ms of voice
    // activity. Start the filter lifetime and playback gain at the DAC
    // attack, even if the first reference frame follows a capture gap.
    bool BeginPlaybackFrame(bool queued, bool discontinuity, const std::int16_t* render,
                            const std::int16_t* first, const std::int16_t* second = nullptr) {
        if (queued && (!age_ || discontinuity) && !HasRender(render)) {
            if (discontinuity) ResetQueue();
            ObserveVoice(first, second);
            return false;
        }
        return BeginFrame(queued, discontinuity);
    }

    bool PlaybackStarted() const { return age_ != 0; }

    bool BeginFrame(bool chime, bool discontinuity) {
        if (!chime || discontinuity) ResetQueue();
        if (!chime || age_ >= kMaxFrames) return false;
        if (age_ == 0) ResetFilter();
        ++age_;
        return true;
    }

    void Subtract(const std::int16_t* render, std::int16_t* first, std::int16_t* second = nullptr) {
        std::copy_n(render, kFrame, history_ + kHistory);
        // Learn only when the reference dominates both microphones. The
        // quieter tail may use the same fit, but must not train on speech.
        const float power = RenderPower();
        // The player can queue a cue several frames before its first DAC
        // sample. Measure near-end activity only while the reference is quiet.
        if (!render_started_) {
            render_started_ = HasRender(render);
            if (render_started_) {
                // A command can start just before the DAC attack. Also
                // protect the last 40 ms of uninterrupted two-mic speech,
                // without treating a click or a brief gap as an onset.
                constexpr unsigned onset = 0x0f;
                if (std::popcount(recent_voice_) >= 6) {
                    // After warmup accept a correlation above 0.5 on
                    // both mics. A reflected cue need not account for
                    // half the energy at any single physical delay.
                    min_render_fraction_ = 0.5f * 0.5f;
                } else if ((recent_voice_ & onset) == onset) {
                    // Less evidence than a sustained voice. Still learn
                    // a clear echo (correlation magnitude above 0.4).
                    min_render_fraction_ = 0.4f * 0.4f;
                }
            } else {
                ObserveVoice(first, second);
            }
        }
        // On the first attack only part of the delay line contains
        // render. A chance match to a short prefix is poor evidence.
        if (render_started_ && render_frames_ < kWarmupFrames) ++render_frames_;
        const bool train = power > kMinRenderPower && power > dominance_ * MeanPower(first, kFrame) &&
                           (!second || power > dominance_ * MeanPower(second, kFrame)) &&
                           (min_render_fraction_ == 0.f ||
                            (TracksRender(first) && (!second || TracksRender(second))));
        if (train) {
            UpdateCovariance();
            UpdateCross(first, 0);
            if (second) UpdateCross(second, 1);
            // Follow the cue attack every frame. Once the response has
            // settled, keep accumulating statistics but factor less often.
            const bool refresh = trained_ < kAttackFrames || (trained_ - kAttackFrames) % 3 == 0;
            if (refresh && !Solve(weights_, second ? 2 : 1)) {
                ResetFilter();
            } else {
                ++trained_;
                SubtractEcho(first, 0, false);
                if (second) SubtractEcho(second, 1, false);
            }
        } else if (trained_ >= kWarmupFrames && power > kTailPower) {
            SubtractEcho(first, 0, true);
            if (second) SubtractEcho(second, 1, true);
        }
        std::move(history_ + kFrame, history_ + kFrame + kHistory, history_);
    }

private:
    // Sample 20.6 ms of delays at 6-sample spacing. Bound the bypass
    // even if the player never signals completion.
    static constexpr int kMaxFrames = 150;
    static constexpr int kTaps = 56;
    static constexpr int kStride = 6;
    static constexpr int kHistory = (kTaps - 1) * kStride;
    static constexpr int kWarmupFrames = (kHistory + kFrame - 1) / kFrame;
    static constexpr int kAttackFrames = 15;  // 150 ms of dominant render.
    static constexpr float kTailPower = 8.f * 8.f;
    static constexpr float kDecay = 0.95f;
    static constexpr float kMinRenderPower = 32.f * 32.f;  // S16 noise floor.
    static constexpr float kDominance = 16.f;              // 12 dB power ratio.
    using Weights = float[kTaps][2];

    static bool HasRender(const std::int16_t* render) {
        return std::any_of(render, render + kFrame,
            [](auto sample) { return std::abs(int(sample)) >= 16; });
    }

    void ObserveVoice(const std::int16_t* first, const std::int16_t* second) {
        const bool active = Active(first) && (!second || Active(second));
        recent_voice_ = static_cast<std::uint8_t>((recent_voice_ << 1) | active);
    }

    void ResetQueue() {
        age_ = 0;
        recent_voice_ = 0;
    }

    void ResetFilter() {
        trained_ = 0;
        render_started_ = false;
        min_render_fraction_ = 0.f;
        render_frames_ = 0;
        std::fill_n(history_, kHistory, 0);
        for (auto& row : covariance_) std::fill_n(row, kTaps, 0.f);
        for (auto& row : cross_) std::fill_n(row, 2, 0.f);
    }

    static float MeanPower(const std::int16_t* samples, int length) {
        std::int64_t power = 0;
        for (int i = 0; i < length; ++i) power += samples[i] * samples[i];
        return static_cast<float>(power) / length;
    }

    bool Active(const std::int16_t* mic) const {
        int sum = 0;
        for (int i = 0; i < kFrame; ++i) sum += mic[i];
        const float mean = static_cast<float>(sum) / kFrame;
        // Five PCM counts RMS at the nominal PDM gain, excluding DC.
        return (MeanPower(mic, kFrame) - mean * mean) * dominance_ > 25.f * kDominance;
    }

    bool TracksRender(const std::int16_t* mic) const {
        // A same-frame fit with many taps can explain unrelated speech.
        // Require one physical delay to explain the requested fraction
        // of mic energy on each channel before updating either fit.
        const float energy = MeanPower(mic, kFrame) * kFrame;
        if (energy == 0.f) return false;
        const float required = render_frames_ < kWarmupFrames ? 0.5f : min_render_fraction_;
        for (int lag = 0; lag <= kHistory; lag += kStride) {
            const auto* ref = history_ + lag;
            std::int64_t dot = 0, power = 0;
            for (int i = 0; i < kFrame; ++i) {
                dot += mic[i] * ref[i];
                power += ref[i] * ref[i];
            }
            if (static_cast<float>(dot) * dot > required * energy * power) return true;
        }
        return false;
    }

    float RenderPower() const {
        // The loopback is AC audio. Keep the mean of each short window
        // in the fit so a fractional cycle cannot leave a step at the
        // frame boundary. Reject a stuck or DC-dominated reference.
        constexpr int count = kFrame + kHistory;
        const float power = MeanPower(history_, count);
        int sum = 0;
        for (auto x : history_) sum += x;
        const float mean = static_cast<float>(sum) / count;
        return mean * mean > 0.5f * power ? 0.f : power;
    }

    void UpdateCovariance() {
        // Adjacent rows are the same window shifted by kStride. Slide
        // each covariance diagonal, updating only the entering/leaving
        // samples. Accumulate in 64 bits even for clipped S16 playback.
        for (int lag = 0; lag < kTaps; ++lag) {
            const auto* delayed = history_ + lag * kStride;
            std::int64_t dot = 0;
            for (int t = 0; t < kFrame; ++t) dot += history_[t] * delayed[t];
            for (int i = lag, j = 0; i < kTaps; ++i, ++j) {
                if (j > 0) {
                    for (int t = (j - 1) * kStride; t < j * kStride; ++t) {
                        dot -= history_[t] * delayed[t];
                        dot += history_[t + kFrame] * delayed[t + kFrame];
                    }
                }
                covariance_[i][j] = kDecay * covariance_[i][j] + static_cast<float>(dot);
            }
        }
    }

    void UpdateCross(const std::int16_t* mic, int channel) {
        for (int i = 0; i < kTaps; ++i) {
            std::int64_t dot = 0;
            for (int t = 0; t < kFrame; ++t) dot += history_[i * kStride + t] * mic[t];
            cross_[i][channel] = kDecay * cross_[i][channel] + static_cast<float>(dot);
        }
    }

    bool Solve(Weights& weights, int channels) const {
        float trace = 0.f;
        for (int i = 0; i < kTaps; ++i) trace += covariance_[i][i];

        // Ridge regression limits subtraction for weak or highly correlated
        // references. Both mics share one Cholesky factor, never the weights.
        const float ridge = 0.003f * trace / kTaps + kFrame * 100.f;
        // Store the upper factor so each elimination step updates contiguous
        // columns. The inner loop can use SIMD without reordering the sums.
        float upper[kTaps][kTaps];
        for (int i = 0; i < kTaps; ++i) {
            auto* row = upper[i];
            for (int j = i; j < kTaps; ++j) row[j] = covariance_[j][i];
            for (int k = 0; k < i; ++k) {
                const float factor = upper[k][i];
                for (int j = i; j < kTaps; ++j) row[j] -= factor * upper[k][j];
            }
            if (!(row[i] + ridge > 0.f)) return false;
            row[i] = std::sqrt(row[i] + ridge);
            for (int j = i + 1; j < kTaps; ++j) row[j] /= row[i];

            for (int c = 0; c < channels; ++c) {
                float b = cross_[i][c];
                for (int j = 0; j < i; ++j) b -= upper[j][i] * weights[j][c];
                weights[i][c] = b / upper[i][i];
            }
        }

        for (int i = kTaps - 1; i >= 0; --i) {
            for (int c = 0; c < channels; ++c) {
                float b = weights[i][c];
                for (int j = i + 1; j < kTaps; ++j) b -= upper[i][j] * weights[j][c];
                weights[i][c] = b / upper[i][i];
            }
        }
        return true;
    }

    void SubtractEcho(std::int16_t* mic, int channel, bool frozen) const {
        float echo[kFrame]{};
        for (int i = kTaps - 1; i >= 0; --i) {
            for (int t = 0; t < kFrame; ++t)
                echo[t] += weights_[i][channel] * history_[i * kStride + t];
        }
        // Even a freshly fitted path can overpredict when the cue
        // decays during speech. Subtract at most the in-phase projection
        // in this frame, never amplify or invert the prediction.
        float dot = 0.f, power = 0.f;
        for (int t = 0; t < kFrame; ++t) {
            dot += mic[t] * echo[t];
            power += echo[t] * echo[t];
        }
        if (!(dot > 0.f && power > 0.f)) return;
        // With no dominant reference, demand stronger evidence before
        // applying an old fit to a near-end syllable.
        const float min_correlation = frozen ? 0.10f : 0.05f;
        if (dot * dot < min_correlation * min_correlation * power * kFrame * MeanPower(mic, kFrame))
            return;
        const float gain = std::min(1.f, dot / power);
        for (int t = 0; t < kFrame; ++t) {
            const float clean = std::clamp(mic[t] - gain * echo[t], -32768.f, 32767.f);
            mic[t] = static_cast<std::int16_t>(std::lround(clean));
        }
    }

    const float dominance_;
    Weights weights_{};
    int trained_ = 0;
    int age_ = 0;
    std::uint8_t recent_voice_ = 0;
    bool render_started_ = false;
    float min_render_fraction_ = 0.f;
    int render_frames_ = 0;
    std::int16_t history_[kHistory + kFrame];
    float covariance_[kTaps][kTaps];
    float cross_[kTaps][2];
};

}  // namespace lva::audio
