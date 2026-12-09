#include "Beamformer.h"

#include <algorithm>
#include <cmath>

namespace tr_afe {

namespace {
constexpr float kPi = 3.14159265358979323846f;
constexpr int kNoiseWarmupFrames = 150;
constexpr int kMaxBurstFrames = 300;
constexpr int kUpdateFrames = 8;
constexpr float kOnsetRatio = 2.f;
constexpr float kNoiseAlpha = 0.001f;  // About 10 s.
constexpr float kFastAlpha = 0.04f;   // About 250 ms.
constexpr float kTargetAlpha = 0.01f;
constexpr float kMinConfidence = 4.f;
constexpr float kMaxWeightPower = 2.f;
}  // namespace

Beamformer::Beamformer(SpatialMode mode) : mode_(mode) {
    if (mode_ == SpatialMode::kDelaySum) return;

    // The sum of three hop-shifted Hann windows is 1.5. Use the square
    // root for analysis and synthesis, then divide out that overlap gain.
    for (int i = 0; i < kWindowSize; ++i) {
        window_[i] = std::sqrt(0.5f - 0.5f * std::cos(2.f * kPi * i / kWindowSize));
    }
    for (int k = 0; k < kFftSize / 2; ++k) {
        twiddles_[k] = std::polar(1.f, -2.f * kPi * k / kFftSize);
    }
    for (unsigned i = 1; i < reverse_.size(); ++i) {
        reverse_[i] = (reverse_[i / 2] >> 1) | ((i & 1u) * (kFftSize / 2));
    }
}

void Beamformer::ResetStatistics() {
    noise_.fill({});
    fast_.fill({});
    target_.fill({});
    weights_.fill({});
    noise_frames_ = 0;
    loud_frames_ = 0;
    ready_ = false;
}

void Beamformer::Reset() {
    primary_.fill(0.f);
    secondary_.fill(0.f);
    overlap_.fill(0.f);
    ResetStatistics();
    had_pair_ = false;
    mix_ = 0.f;
    reference_mix_ = 0.f;
}

void Beamformer::Transform(Spectrum& spectrum, bool inverse) const {
    for (unsigned i = 0; i < reverse_.size(); ++i) {
        if (i < reverse_[i]) std::swap(spectrum[i], spectrum[reverse_[i]]);
    }
    for (int size = 2; size <= kFftSize; size *= 2) {
        const int half = size / 2;
        for (int from = 0; from < kFftSize; from += size) {
            for (int j = 0; j < half; ++j) {
                const Complex w = twiddles_[j * (kFftSize / size)];
                const Complex even = spectrum[from + j];
                const Complex odd = (inverse ? std::conj(w) : w) * spectrum[from + j + half];
                spectrum[from + j] = even + odd;
                spectrum[from + j + half] = even - odd;
            }
        }
    }
}

void Beamformer::Smooth(Covariance& state, const Covariance& value, float alpha) {
    state.aa += alpha * (value.aa - state.aa);
    state.bb += alpha * (value.bb - state.bb);
    state.ab += alpha * (value.ab - state.ab);
}

Beamformer::Weights Beamformer::Solve(const Covariance& noise, const Covariance& signal,
                                      float& confidence) {
    using C = std::complex<double>;
    // Regularize the background estimate before whitening the target.
    const double load = 0.01 * (noise.aa + noise.bb) + 1e-9;
    const double l00 = std::sqrt(noise.aa + load);
    const C l10 = std::conj(C(noise.ab)) / l00;
    const double diagonal = noise.bb + load - std::norm(l10);
    if (diagonal <= 0.0) return {};
    const double l11 = std::sqrt(diagonal);
    const double ia = 1.0 / l00;
    const C ib = -l10 / (l00 * l11);
    const double ic = 1.0 / l11;
    const C ab = signal.ab;
    const double aa = ia * ia * signal.aa;
    const C cross = ia * (std::conj(ib) * double(signal.aa) + ic * ab);
    const double bb = std::norm(ib) * signal.aa + ic * ic * signal.bb +
                      2.0 * ic * (ib * ab).real();
    const double magnitude = std::abs(cross);
    const double gap = std::hypot(aa - bb, 2.0 * magnitude);
    const double lambda = (aa + bb + gap) / 2.0;
    if (lambda < kMinConfidence || gap < 0.5 * lambda || magnitude < 1e-9) return {};

    const double angle = 0.5 * std::atan2(2.0 * magnitude, aa - bb);
    const double u0 = std::cos(angle);
    const C u1 = std::conj(cross) * (std::sin(angle) / magnitude);
    // Preserve the estimated target response at the reference microphone.
    const C w0 = (ia * u0 + std::conj(ib) * u1) * (l00 * u0);
    const C w1 = ic * u1 * (l00 * u0);
    const double power = std::norm(w0) + std::norm(w1);
    if (!std::isfinite(power) || power > kMaxWeightPower || power < 0.125) return {};

    confidence = static_cast<float>(lambda);
    return {Complex(w0), Complex(w1)};
}

void Beamformer::Learn() {
    float fast_power = 0.f;
    float noise_power = 0.f;
    for (int k = kFirstVoiceBin; k <= kLastVoiceBin; ++k) {
        const Covariance current{std::norm(a_[k]), std::norm(b_[k]), a_[k] * std::conj(b_[k])};
        Smooth(fast_[k], current, kFastAlpha);
        fast_power += fast_[k].aa + fast_[k].bb;
        noise_power += noise_[k].aa + noise_[k].bb;
    }

    if (noise_frames_ < kNoiseWarmupFrames) {
        const float alpha = 1.f / ++noise_frames_;
        for (int k = kFirstVoiceBin; k <= kLastVoiceBin; ++k) {
            const Covariance current{std::norm(a_[k]), std::norm(b_[k]), a_[k] * std::conj(b_[k])};
            Smooth(noise_[k], current, alpha);
            fast_[k] = noise_[k];
        }
        return;
    }

    const bool loud = fast_power > kOnsetRatio * noise_power && fast_power > 1e-6f;
    loud_frames_ = loud ? std::min(loud_frames_ + 1, kMaxBurstFrames + 1) : 0;
    const bool burst = loud_frames_ > 0 && loud_frames_ <= kMaxBurstFrames;
    const bool update = burst && loud_frames_ % kUpdateFrames == 0;
    std::array<Weights, kLastVoiceBin - kFirstVoiceBin + 1> candidates;
    int supported_bins = 0;
    for (int k = kFirstVoiceBin; k <= kLastVoiceBin; ++k) {
        auto& noise = noise_[k];
        auto& target = target_[k];
        if (burst) {
            Smooth(target, {fast_[k].aa - noise.aa, fast_[k].bb - noise.bb,
                            fast_[k].ab - noise.ab}, kTargetAlpha);
        } else {
            const Covariance current{std::norm(a_[k]), std::norm(b_[k]), a_[k] * std::conj(b_[k])};
            Smooth(noise, current, kNoiseAlpha);
            Smooth(target, {}, kTargetAlpha);
        }
        if (update) {
            float confidence = 0.f;
            candidates[k - kFirstVoiceBin] = Solve(noise, target, confidence);
            if (confidence >= kMinConfidence) ++supported_bins;
        }
    }
    if (update) {
        ready_ = supported_bins >= 12;
        if (ready_) {
            for (int k = kFirstVoiceBin; k <= kLastVoiceBin; ++k) {
                const auto& candidate = candidates[k - kFirstVoiceBin];
                weights_[k].a += 0.25f * (candidate.a - weights_[k].a);
                weights_[k].b += 0.25f * (candidate.b - weights_[k].b);
            }
        }
    }
    if (loud_frames_ > kMaxBurstFrames) ready_ = false;
}

bool Beamformer::Process(const FloatFrame& primary, const FloatFrame& secondary,
                         bool freeze, bool pair_usable, bool primary_usable,
                         FloatFrame& beam, FloatFrame& reference) {
    std::move(primary_.begin() + kHop, primary_.end(), primary_.begin());
    std::move(secondary_.begin() + kHop, secondary_.end(), secondary_.begin());
    std::copy(primary.begin(), primary.end(), primary_.end() - kHop);
    std::copy(secondary.begin(), secondary.end(), secondary_.end() - kHop);

    if (mode_ == SpatialMode::kMvdr) {
        if (had_pair_ && !pair_usable) ResetStatistics();
        had_pair_ = pair_usable;

        for (int i = 0; i < kWindowSize; ++i) {
            packed_[i] = Complex(primary_[i], secondary_[i]) * window_[i];
        }
        std::fill(packed_.begin() + kWindowSize, packed_.end(), Complex{});
        Transform(packed_, false);
        for (int k = 0; k < kBins; ++k) {
            const Complex mirror = std::conj(packed_[(kFftSize - k) % kFftSize]);
            a_[k] = 0.5f * (packed_[k] + mirror);
            b_[k] = Complex(0.f, -0.5f) * (packed_[k] - mirror);
        }
        if (!freeze && pair_usable) Learn();
        for (int k = 0; k < kBins; ++k) {
            synthesis_[k] = std::conj(weights_[k].a) * a_[k] +
                            std::conj(weights_[k].b) * b_[k];
        }
        for (int k = 1; k < kFftSize / 2; ++k) {
            synthesis_[kFftSize - k] = std::conj(synthesis_[k]);
        }
        Transform(synthesis_, true);
        for (int i = 0; i < kWindowSize; ++i) {
            overlap_[i] += synthesis_[i].real() * window_[i] / (1.5f * kFftSize);
        }
    }

    const bool use_beam = pair_usable && (mode_ == SpatialMode::kDelaySum || ready_);
    const float desired_mix = use_beam ? 1.f : 0.f;
    const float next_mix = freeze && pair_usable
                               ? mix_ : std::clamp(desired_mix, mix_ - 1.f, mix_ + 0.25f);
    // Freeze steering between healthy microphones only. A channel that
    // failed since the last frame must not remain the fallback reference.
    const float next_reference_mix = freeze && pair_usable ? reference_mix_
                                                            : (primary_usable ? 0.f : 1.f);
    for (int i = 0; i < kHop; ++i) {
        const float fraction = static_cast<float>(i + 1) / kHop;
        const float rm = reference_mix_ + (next_reference_mix - reference_mix_) * fraction;
        reference[i] = primary_[i] + rm * (secondary_[i] - primary_[i]);
        const float m = mix_ + (next_mix - mix_) * fraction;
        const float spatial = mode_ == SpatialMode::kDelaySum
                                  ? 0.5f * (primary_[i] + secondary_[i]) : overlap_[i];
        beam[i] = reference[i] + m * (spatial - reference[i]);
    }
    mix_ = next_mix;
    reference_mix_ = next_reference_mix;
    if (mode_ == SpatialMode::kMvdr) {
        std::move(overlap_.begin() + kHop, overlap_.end(), overlap_.begin());
        std::fill(overlap_.end() - kHop, overlap_.end(), 0.f);
    }
    return mix_ > 0.f;
}

}  // namespace tr_afe
