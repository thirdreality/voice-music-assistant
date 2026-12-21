#include "Beamformer.h"

#include <algorithm>
#include <cmath>

namespace tr_afe {

namespace {
constexpr float kPi = 3.14159265358979323846f;
constexpr int kNoiseWarmupFrames = 150;
constexpr int kAutoWarmupFrames = 100;
constexpr int kMaxBurstFrames = 300;
constexpr int kUpdateFrames = 8;
constexpr int kTargetReleaseFrames = 20;
constexpr int kLagConfirmFrames = 3;
constexpr int kLagHoldFrames = 20;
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
    pending_count_ = pending_next_ = 0;
    noise_frames_ = 0;
    quiet_frames_ = 0;
    quiet_window_hold_ = 0;
    loud_frames_ = 0;
    ready_ = false;
    quiet_room_ = low_noise_ = initialized_ = false;
    directional_ = false;
    shared_voice_ = false;
    shared_detail_ = false;
    impulse_mix_ = speech_mix_ = preference_ = quiet_bias_ = 0.f;
    noisy_primary_ = false;
}

void Beamformer::Reset() {
    secondary_tail_.fill(0.f);
    lag_ = candidate_lag_ = confirmations_ = lag_hold_ = 0;
    primary_.fill(0.f);
    secondary_.fill(0.f);
    overlap_.fill(0.f);
    ResetStatistics();
    had_pair_ = false;
    weak_mix_ = sum_mix_ = mvdr_mix_ = 0.f;
    coherent_frames_ = clean_frames_ = 0;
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

Beamformer::Covariance Beamformer::BinCovariance(int bin) const {
    return {std::norm(a_[bin]), std::norm(b_[bin]), a_[bin] * std::conj(b_[bin])};
}

void Beamformer::Learn() {
    float fast_a = 0.f, fast_b = 0.f, noise_a = 0.f, noise_b = 0.f;
    float power = 0.f;
    for (int k = kFirstVoiceBin; k <= kLastVoiceBin; ++k) {
        const auto sample = BinCovariance(k);
        power += sample.aa + sample.bb;
        Smooth(fast_[k], sample, kFastAlpha);
        fast_a += fast_[k].aa;
        fast_b += fast_[k].bb;
        noise_a += noise_[k].aa;
        noise_b += noise_[k].bb;
    }

    // Three PCM counts of equivalent broadband noise. The Hann
    // analysis window has half power. Require a quiet pair to finish
    // initialization early. Latch that decision across speech onsets.
    constexpr float floor = 3.f / 32768.f;
    constexpr float min_noise = floor * floor * (kWindowSize / 2) *
                                (kLastVoiceBin - kFirstVoiceBin + 1);
    const bool automatic = mode_ == SpatialMode::kAuto;
    const float floor_power = std::max(noise_a, noise_b);
    if (automatic && noise_frames_ == kAutoWarmupFrames && floor_power < min_noise)
        initialized_ = true;
    // Hysteresis keeps small changes in the learned background from
    // repeatedly restarting the AEC framer. A real render always wins.
    quiet_room_ = initialized_ && automatic &&
                  floor_power < (quiet_room_ ? 2.f : 1.f) * min_noise;
    // Speech can raise the slow background estimate. Allow recovery up
    // to 12 counts only after a quiet 30 ms window (1.5 counts RMS
    // across the pair), for at most one burst. Otherwise the denoiser
    // would also restore continuous fan noise and broadband hiss.
    if (power < 0.5f * min_noise)
        quiet_window_hold_ = kMaxBurstFrames;
    else if (quiet_window_hold_ > 0)
        --quiet_window_hold_;
    low_noise_ = quiet_window_hold_ > 0 && floor_power < 16.f * min_noise;
    if (!initialized_) {
        // Downweight onsets and reject large bursts in a quiet room.
        // Use one covariance weight for both mics and still advance the
        // warmup clock if a sustained level change occurs.
        float alpha = 1.f / ++noise_frames_;
        initialized_ = noise_frames_ == kNoiseWarmupFrames;
        if (automatic && noise_frames_ > 8 && floor_power < min_noise) {
            const float limit = 4.f * (noise_a + noise_b);
            if (limit > 1e-8f && power > limit) {
                if (power > 4.f * limit) return;
                alpha *= limit / power;
            }
        }
        for (int k = kFirstVoiceBin; k <= kLastVoiceBin; ++k) {
            Smooth(noise_[k], BinCovariance(k), alpha);
            fast_[k] = noise_[k];
        }
        return;
    }

    const float fast_power = fast_a + fast_b;
    const float noise_power = noise_a + noise_b;
    const bool loud = fast_power > kOnsetRatio * noise_power && fast_power > 1e-6f;
    loud_frames_ = loud ? std::min(loud_frames_ + 1, kMaxBurstFrames + 1) : 0;
    if (mode_ == SpatialMode::kAuto) {
        // Release the previous talker's direction during a pause. Keep the
        // noise estimate and allow the old weights to fade out first.
        quiet_frames_ = loud ? 0 : std::min(quiet_frames_ + 1, kTargetReleaseFrames);
        if (quiet_frames_ == kTargetReleaseFrames) {
            ready_ = false;
            target_.fill({});
            if (mvdr_mix_ == 0.f) weights_.fill({});
        }
    }
    const bool burst = loud_frames_ > 0 && loud_frames_ <= kMaxBurstFrames;
    // Compare the voice band with each microphone's own background.
    // Higher sensitivity alone must not make a channel win. Use the
    // same settled noise estimates as the spatial filter.
    shared_voice_ = false;
    preference_ = 0.f;
    if (mode_ == SpatialMode::kAuto && burst && loud_frames_ >= 3 &&
        std::max(noise_a, noise_b) >= min_noise &&
        noise_a > 1e-8f && noise_b > 1e-8f) {
        const float a = fast_a / noise_a;
        const float b = fast_b / noise_b;
        shared_voice_ = std::min(a, b) > 1.5f;
        const float advantage = std::max(a, b) / std::max(1.f, std::min(a, b));
        // Retain the beam for similar SNR. Fade to the cleaner microphone
        // over the next 6 dB rather than switching on each syllable.
        const float weight = std::clamp((advantage - 2.f) / 6.f, 0.f, 1.f);
        preference_ = b > a ? weight : -weight;
    }
    // With a low noise floor, compare the relative SNR of the two
    // channels. A louder microphone alone must not win. Blend toward
    // the better channel even for a small sustained advantage.
    quiet_bias_ = 0.f;
    if (mode_ == SpatialMode::kAuto && burst && loud_frames_ >= 3 &&
        std::max(noise_a, noise_b) < min_noise &&
        std::min(noise_a, noise_b) > min_noise / 64.f) {
        const float a = fast_a / noise_a;
        const float b = fast_b / noise_b;
        if (std::min(a, b) > 2.f)
            quiet_bias_ = std::clamp((b - a) / (a + b), -0.65f, 0.65f);
    }
    // The beam normally falls back to the primary between syllables.
    // Avoid feeding its noise back into NS when the settled voice-band
    // noise is >9 dB higher. A weak secondary may simply have lower gain.
    noisy_primary_ = mode_ == SpatialMode::kAuto && noise_b >= min_noise * 0.25f &&
                     noise_a > 8.f * noise_b &&
                     (!loud || fast_b - noise_b >= 0.25f * (fast_a - noise_a));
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
            Smooth(noise, BinCovariance(k), kNoiseAlpha);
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

bool Beamformer::FilterBackground() {
    if (mode_ != SpatialMode::kAuto || clean_frames_ < kWindowFrames ||
        !initialized_) return false;

    // Require correlation across a broad band. A single tone, diffuse
    // noise, and duplicate mic channels give no useful spatial contrast.
    int shared = 0, identical = 0, present = 0;
    for (int k = kFirstVoiceBin; k <= kLastVoiceBin; ++k) {
        const auto& n = noise_[k];
        const float cross = std::norm(n.ab);
        const float power = n.aa * n.bb;
        if (cross <= 0.4f * power) continue;
        ++shared;
        if (cross > 0.95f * power) ++identical;
        // A cached direction alone must not keep the filter active after
        // the background disappears or the echo canceller releases playback.
        const auto& recent = fast_[k];
        if (std::norm(recent.ab) > 0.15f * recent.aa * recent.bb &&
            std::real(recent.ab * std::conj(n.ab)) > 0.f) ++present;
    }
    constexpr int bins = kLastVoiceBin - kFirstVoiceBin + 1;
    if (shared < (directional_ ? bins / 5 : bins / 4) || identical > bins / 2 ||
        present < bins / 10) return false;

    for (int k = kFirstVoiceBin; k <= kLastVoiceBin; ++k) {
        const auto& n = noise_[k];
        const auto& recent = fast_[k];
        const float coherence = std::norm(n.ab) / (n.aa * n.bb + 1e-20f);
        float mix = std::clamp(2.f * (coherence - 0.15f), 0.f, 1.f);
        if (mix == 0.f) continue;

        // A louder arrival can share the background direction. Preserve
        // most of the beam when the two cross spectra agree within 60°.
        if (recent.aa + recent.bb > 2.f * (n.aa + n.bb) &&
            std::real(recent.ab * std::conj(n.ab)) > 0.5f * std::abs(recent.ab) * std::abs(n.ab)) {
            mix *= 0.3f;
        }
        // Predict the part of A explained by the learned background on B.
        const Complex prediction = (n.ab / (n.bb + 0.02f * n.aa + 1e-10f)) * b_[k];
        synthesis_[k] += mix * (a_[k] - prediction - synthesis_[k]);
    }
    return true;
}

// Evaluate just the central lags of the generalized cross-correlation.
// Partial whitening limits dominant tones without giving weak noise
// bins the same weight as speech. Positive lag means B arrives later.
std::optional<int> Beamformer::EstimateLag() const {
    constexpr int last_bin = 192;  // 6 kHz
    std::array<float, 2 * kMaxLag + 1> scores{};
    float total = 0.f;
    for (int k = kFirstVoiceBin; k <= last_bin; ++k) {
        const float power = std::norm(a_[k]) + std::norm(b_[k]);
        const float weight = 1.f / std::sqrt(power + 1e-7f);
        const Complex cross = (2.f * weight) * a_[k] * std::conj(b_[k]);
        total += power * weight;
        scores[kMaxLag] += cross.real();
        for (int lag = 1; lag <= kMaxLag; ++lag) {
            const int phase = k * lag % kFftSize;
            const auto w = phase < kFftSize / 2 ? twiddles_[phase] : -twiddles_[phase - kFftSize / 2];
            const float re = cross.real() * w.real();
            const float im = cross.imag() * w.imag();
            scores[kMaxLag + lag] += re - im;
            scores[kMaxLag - lag] += re + im;
        }
    }
    const auto best = std::max_element(scores.begin(), scores.end());
    const int lag = int(best - scores.begin()) - kMaxLag;
    const float peak = *best;
    *best = 0.f;
    // Reject weak and ambiguous peaks, including silence.
    const float runner_up = *std::max_element(scores.begin(), scores.end());
    if (peak <= 0.28f * total || peak - runner_up < 0.024f * total) return std::nullopt;
    return lag;
}

int Beamformer::UpdateLag() {
    // The loudspeaker can dominate both mics during double talk. Keep
    // the AEC input geometry fixed through playback and its hangover.
    if (clean_frames_ < kWindowFrames) {
        candidate_lag_ = confirmations_ = lag_hold_ = 0;
        return 0;
    }
    const auto lag = EstimateLag();
    if (!lag || *lag != candidate_lag_) confirmations_ = 0;
    if (lag) {
        candidate_lag_ = *lag;
        confirmations_ = std::min(confirmations_ + 1, kLagConfirmFrames);
        if (confirmations_ == kLagConfirmFrames) {
            lag_hold_ = kLagHoldFrames;
            return *lag;
        }
    }
    if (lag_hold_ > 0) --lag_hold_;
    return lag_hold_ ? lag_ : 0;
}

float Beamformer::Secondary(int i) const {
    return i < 0 ? secondary_tail_[kMaxLag + i] : secondary_[i];
}

void Beamformer::UpdateSpectrum(bool pair_usable, Learning learning) {
    if (had_pair_ && !pair_usable) {
        ResetStatistics();
        overlap_.fill(0.f);
    }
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
    // Do not use the tail of a render or failed channel as a target.
    clean_frames_ = learning == Learning::Target ? std::min(clean_frames_ + 1, kWindowFrames) : 0;
    if (clean_frames_ == kWindowFrames) Learn();
    else quiet_window_hold_ = 0;
    if (learning == Learning::Echo) {
        // Only update interference statistics, never steering, during render.
        for (int k = kFirstVoiceBin; k <= kLastVoiceBin; ++k) {
            Smooth(noise_[k], BinCovariance(k), kNoiseAlpha);
        }
    }
    for (int k = 0; k < kBins; ++k) {
        synthesis_[k] = std::conj(weights_[k].a) * a_[k] +
                        std::conj(weights_[k].b) * b_[k];
    }
    directional_ = FilterBackground();
    // Keep learning even when neither spectral path contributes to
    // this hop. Save only the positive bins until their overlap is needed.
    constexpr int depth = kWindowFrames - 1;
    if (!ready_ && !directional_ && mvdr_mix_ == 0.f) {
        std::copy_n(synthesis_.begin(), kBins, pending_[pending_next_].begin());
        pending_next_ = (pending_next_ + 1) % depth;
        pending_count_ = std::min(depth, pending_count_ + 1);
        return;
    }
    // Reuse the forward transform buffer. Add oldest first, preserving
    // the rounding order of the original overlap-add at each transition.
    while (pending_count_) {
        const auto& bins = pending_[(pending_next_ + depth - pending_count_) % depth];
        std::copy(bins.begin(), bins.end(), packed_.begin());
        AddOverlap(packed_, pending_count_ * kHop);
        --pending_count_;
    }
    AddOverlap(synthesis_, 0);
}

void Beamformer::AddOverlap(Spectrum& spectrum, int offset) {
    for (int k = 1; k < kFftSize / 2; ++k) {
        spectrum[kFftSize - k] = std::conj(spectrum[k]);
    }
    Transform(spectrum, true);
    for (int i = offset; i < kWindowSize; ++i) {
        overlap_[i - offset] += spectrum[i].real() * window_[i] / (1.5f * kFftSize);
    }
}

float Beamformer::UpdateCoherence(bool pair_usable, int lag) {
    // Evaluate the delayed pair actually being mixed. Uncalibrated phase
    // opposition or large level imbalance makes a fixed sum unsafe in Auto.
    float next_weak = 0.f;
    float aa = 0.f, bb = 0.f, ab = 0.f;
    for (int i = 0; i < kHop; ++i) {
        aa += primary_[i] * primary_[i];
        const float aligned = Secondary(i + lag);
        bb += aligned * aligned;
        ab += primary_[i] * aligned;
    }
    const bool balanced = pair_usable && std::min(aa, bb) > 0.25f * std::max(aa, bb);
    const float scale = std::sqrt(aa * bb);
    const bool aligned = balanced && ab > 0.35f * scale;
    // At low levels independent mic noise can mask coherence, even
    // when the same voice reaches both microphones. Keep at least
    // half of the normal beam. Never steer on speaker playback.
    if (clean_frames_ == kWindowFrames && balanced && ab > -0.25f * scale) {
        constexpr float limit = 16.f / 32768.f;
        next_weak = 0.5f * std::max(0.f, 1.f - (aa + bb) / (2.f * kHop * limit * limit));
    }
    // Uncorrelated interference on one channel is not evidence of
    // stronger speech. Require a shared arrival even for unequal levels.
    shared_voice_ = shared_voice_ && clean_frames_ == kWindowFrames &&
                    !directional_ && ab > 0.2f * scale;
    if (!shared_voice_) preference_ = 0.f;
    if (clean_frames_ == kWindowFrames && aligned && !directional_ &&
        ab > 0.65f * scale && quiet_bias_ != 0.f) preference_ = quiet_bias_;
    if (noisy_primary_ && clean_frames_ == kWindowFrames && pair_usable &&
        !directional_ && preference_ >= 0.f)
        preference_ = 1.f;

    // A correlated vowel alone doesn't imply that the upper band is
    // usable. Check the aligned pair's first differences before allowing
    // the denoiser to restore detail.
    shared_detail_ = false;
    impulse_mix_ = 0.f;
    if (clean_frames_ == kWindowFrames && pair_usable && !directional_) {
        if (shared_voice_) {
            float da = 0.f, db = 0.f, cross = 0.f;
            for (int i = 1; i < kHop; ++i) {
                const float x = primary_[i] - primary_[i - 1];
                const float y = Secondary(i + lag) - Secondary(i - 1 + lag);
                da += x * x;
                db += y * y;
                cross += x * y;
            }
            shared_detail_ = cross > 0.35f * std::sqrt(da * db);
        }
        // A local knock may raise one channel's apparent SNR while
        // destroying its correlation. Trust only a healthy, non-flat peer.
        constexpr float strong = 64.f / 32768.f;
        constexpr float live = 3.f / 32768.f;
        if (std::max(aa, bb) > kHop * strong * strong &&
            std::min(aa, bb) > kHop * live * live &&
            std::max(aa, bb) > 16.f * std::min(aa, bb) && std::abs(ab) < 0.25f * scale) {
            impulse_mix_ = aa > bb ? 1.f : -1.f;
        }
    }
    coherent_frames_ = aligned ? std::min(8, coherent_frames_ + 1)
                               : (ab <= 0.f || !pair_usable ? 0 : std::max(0, coherent_frames_ - 1));
    return next_weak;
}

bool Beamformer::Process(const FloatFrame& primary, const FloatFrame& secondary,
                         Diagnostics& state,
                         FloatFrame& beam, FloatFrame& reference, FloatFrame* speech) {
    // The existing overlap supplies lookahead. Keep the preceding samples
    // as well so advancing or delaying B does not shift the output timeline.
    std::copy_n(secondary_.begin() + kHop - kMaxLag, kMaxLag, secondary_tail_.begin());
    std::move(primary_.begin() + kHop, primary_.end(), primary_.begin());
    std::move(secondary_.begin() + kHop, secondary_.end(), secondary_.begin());
    std::copy(primary.begin(), primary.end(), primary_.end() - kHop);
    std::copy(secondary.begin(), secondary.end(), secondary_.end() - kHop);

    const bool pair_usable = state.primary_ok && state.secondary_ok;
    const bool was_directional = directional_;
    const bool adaptive = mode_ != SpatialMode::kDelaySum;
    if (adaptive) UpdateSpectrum(pair_usable, state.learning);

    const bool automatic = mode_ == SpatialMode::kAuto;
    const int next_lag = automatic ? UpdateLag() : 0;
    const float next_weak = automatic ? UpdateCoherence(pair_usable, next_lag) : 0.f;
    const bool sum = pair_usable && (mode_ == SpatialMode::kDelaySum ||
        (automatic && coherent_frames_ >= (sum_mix_ > 0.f ? 2 : 6)));
    const auto fade = [pair_usable](float mix, bool selected) {
        return pair_usable ? std::clamp(selected ? 1.f : 0.f, mix - 0.25f, mix + 0.25f) : 0.f;
    };
    const bool use_spectrum = ready_ || directional_;
    const float next_mvdr = fade(mvdr_mix_, use_spectrum);
    const float next_sum = fade(sum_mix_, sum && !use_spectrum);
    const float weak = pair_usable && clean_frames_ == kWindowFrames ? weak_mix_ : 0.f;
    // Do not reintroduce a rejected background through the raw sum on
    // the wake branch. Keep weak consonants for the speech denoiser.
    const bool steer = automatic && pair_usable && clean_frames_ == kWindowFrames &&
                       !directional_;
    const float previous = steer ? speech_mix_ : 0.f;
    speech_mix_ = steer ? std::clamp(preference_, previous - 0.16f, previous + 0.16f) : 0.f;
    if (impulse_mix_ != 0.f) speech_mix_ = impulse_mix_;
    const float wake_start = was_directional ? 0.f : weak;
    const float wake_end = directional_ ? 0.f : next_weak;
    const float next_reference_mix = state.primary_ok || !state.secondary_ok ? 0.f : 1.f;
    for (int i = 0; i < kHop; ++i) {
        const float fraction = static_cast<float>(i + 1) / kHop;
        const float rm = reference_mix_ + (next_reference_mix - reference_mix_) * fraction;
        reference[i] = primary_[i] + rm * (secondary_[i] - primary_[i]);
        const float old = Secondary(i + lag_);
        const float aligned = old + fraction * (Secondary(i + next_lag) - old);
        const float fixed = 0.5f * (primary_[i] + aligned);
        const float ds = sum_mix_ + (next_sum - sum_mix_) * fraction;
        const float mv = mvdr_mix_ + (next_mvdr - mvdr_mix_) * fraction;
        beam[i] = reference[i] + ds * (fixed - reference[i]) + mv * (overlap_[i] - reference[i]);
        const float correction = fixed - beam[i];
        if (speech) {
            const float mixed = beam[i] + (weak + fraction * (next_weak - weak)) * correction;
            const float fade_in = impulse_mix_ != 0.f ? std::min(1.f, 8.f * fraction) : fraction;
            const float mix = previous + fade_in * (speech_mix_ - previous);
            const float selected = mix > 0.f ? aligned : primary_[i];
            (*speech)[i] = mixed + std::abs(mix) * (selected - mixed);
        }
        beam[i] += (wake_start + fraction * (wake_end - wake_start)) * correction;
    }
    lag_ = next_lag;
    weak_mix_ = next_weak;
    sum_mix_ = next_sum;
    mvdr_mix_ = next_mvdr;
    state.sum_mix = next_sum + wake_end * (1.f - next_sum);
    state.mvdr_mix = next_mvdr * (1.f - wake_end);
    state.warmup_frames = noise_frames_;
    state.weights_ready = ready_;
    reference_mix_ = next_reference_mix;
    if (adaptive) {
        std::move(overlap_.begin() + kHop, overlap_.end(), overlap_.begin());
        std::fill(overlap_.end() - kHop, overlap_.end(), 0.f);
    }
    return state.sum_mix > 0.f || state.mvdr_mix > 0.f;
}

}  // namespace tr_afe
