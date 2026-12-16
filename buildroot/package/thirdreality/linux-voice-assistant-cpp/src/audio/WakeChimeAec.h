#pragma once

#include <algorithm>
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

    bool BeginFrame(bool chime, bool discontinuity) {
        if (!chime || discontinuity) age_ = 0;
        if (!chime || age_ >= kMaxFrames) return false;
        if (age_ == 0) ResetFilter();
        ++age_;
        return true;
    }

    void Subtract(const std::int16_t* render, std::int16_t* first, std::int16_t* second = nullptr) {
        std::copy_n(render, kFrame, history_ + kHistory);
        // A loud near-end voice can fit the same frequencies as a weak
        // cue. Freeze the estimate and pass speech through unless loopback
        // dominates both microphones by 12 dB over the room response.
        const float render_power = MeanPower(history_, kHistory + kFrame);
        if (render_power > kMinRenderPower && render_power > kDominance * MeanPower(first, kFrame) &&
            (!second || render_power > kDominance * MeanPower(second, kFrame))) {
            int sums[kTaps]{};
            UpdateCovariance(sums);
            UpdateCross(first, sums, 0);
            if (second) UpdateCross(second, sums, 1);

            Weights weights;
            if (Solve(weights, second ? 2 : 1)) {
                SubtractEcho(first, sums, weights, 0);
                if (second) SubtractEcho(second, sums, weights, 1);
            }
        }
        std::move(history_ + kFrame, history_ + kFrame + kHistory, history_);
    }

private:
    // The narrow-band cue needs a short room response, not a full music
    // filter. Sample 20.6 ms of delays at 6-sample spacing. Bound the bypass
    // even if the player never signals completion.
    static constexpr int kMaxFrames = 150;
    static constexpr int kTaps = 56;
    static constexpr int kStride = 6;
    static constexpr int kHistory = (kTaps - 1) * kStride;
    static constexpr float kDecay = 0.95f;
    static constexpr float kMinRenderPower = 32.f * 32.f;  // S16 noise floor.
    static constexpr float kDominance = 16.f;              // 12 dB power ratio.
    using Weights = float[kTaps][2];

    void ResetFilter() {
        std::fill_n(history_, kHistory, 0);
        for (auto& row : covariance_) std::fill_n(row, kTaps, 0.f);
        for (auto& row : cross_) std::fill_n(row, 2, 0.f);
    }

    static float MeanPower(const std::int16_t* samples, int length) {
        std::int64_t power = 0;
        for (int i = 0; i < length; ++i) power += samples[i] * samples[i];
        return static_cast<float>(power) / length;
    }

    void UpdateCovariance(int* sum) {
        // Adjacent rows are the same window shifted by kStride. Slide
        // each covariance diagonal, updating only the entering/leaving
        // samples. Accumulate in 64 bits even for clipped S16 playback.
        for (int i = 0; i < kTaps; ++i) {
            for (int t = 0; t < kFrame; ++t) sum[i] += history_[i * kStride + t];
        }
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
                const double centered = dot - double(sum[i]) * sum[j] / kFrame;
                covariance_[i][j] = kDecay * covariance_[i][j] + static_cast<float>(centered);
            }
        }
    }

    void UpdateCross(const std::int16_t* mic, const int* sum, int channel) {
        int total = 0;
        for (int t = 0; t < kFrame; ++t) total += mic[t];
        for (int i = 0; i < kTaps; ++i) {
            std::int64_t dot = 0;
            for (int t = 0; t < kFrame; ++t) dot += history_[i * kStride + t] * mic[t];
            const double centered = dot - double(sum[i]) * total / kFrame;
            cross_[i][channel] = kDecay * cross_[i][channel] + static_cast<float>(centered);
        }
    }

    bool Solve(Weights& weights, int channels) const {
        float trace = 0.f;
        for (int i = 0; i < kTaps; ++i) trace += covariance_[i][i];

        // Ridge regression limits subtraction for weak or highly correlated
        // references. Both mics share one Cholesky factor, never the weights.
        const float ridge = 0.002f * trace / kTaps + kFrame * 100.f;
        float lower[kTaps][kTaps];
        for (int i = 0; i < kTaps; ++i) {
            for (int j = 0; j <= i; ++j) {
                float r = covariance_[i][j];
                for (int k = 0; k < j; ++k) r -= lower[i][k] * lower[j][k];
                if (i == j) {
                    if (!(r + ridge > 0.f)) return false;
                    lower[i][i] = std::sqrt(r + ridge);
                } else {
                    lower[i][j] = r / lower[j][j];
                }
            }
            for (int c = 0; c < channels; ++c) {
                float b = cross_[i][c];
                for (int j = 0; j < i; ++j) b -= lower[i][j] * weights[j][c];
                weights[i][c] = b / lower[i][i];
            }
        }

        for (int i = kTaps - 1; i >= 0; --i) {
            for (int c = 0; c < channels; ++c) {
                float b = weights[i][c];
                for (int j = i + 1; j < kTaps; ++j) b -= lower[j][i] * weights[j][c];
                weights[i][c] = b / lower[i][i];
            }
        }
        return true;
    }

    void SubtractEcho(std::int16_t* mic, const int* sum, const Weights& weights, int channel) const {
        float echo[kFrame]{};
        for (int i = kTaps - 1; i >= 0; --i) {
            const float mean = static_cast<float>(sum[i]) / kFrame;
            for (int t = 0; t < kFrame; ++t)
                echo[t] += weights[i][channel] * (history_[i * kStride + t] - mean);
        }
        for (int t = 0; t < kFrame; ++t) {
            const float clean = std::clamp(mic[t] - echo[t], -32768.f, 32767.f);
            mic[t] = static_cast<std::int16_t>(std::lround(clean));
        }
    }

    int age_ = 0;
    std::int16_t history_[kHistory + kFrame];
    float covariance_[kTaps][kTaps];
    float cross_[kTaps][2];
};

}  // namespace lva::audio
