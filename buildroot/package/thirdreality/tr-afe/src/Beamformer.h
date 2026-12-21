#pragma once

#include <array>
#include <complex>
#include <optional>

#include "tr_afe/Frontend.h"

namespace tr_afe {

using FloatFrame = std::array<float, kFrameSamples>;

class Beamformer {
public:
    explicit Beamformer(SpatialMode mode);
    void Reset();
    bool Process(const FloatFrame& primary, const FloatFrame& secondary,
                 Diagnostics& state,
                 FloatFrame& beam, FloatFrame& reference, FloatFrame* speech = nullptr);

    bool QuietRoom() const { return quiet_room_; }
    bool FilteredLowNoise() const { return directional_ && low_noise_; }
    bool HasSharedDetail() const { return shared_voice_ && shared_detail_; }
    bool HasSharedVoice() const { return shared_voice_; }

private:
    static constexpr int kFftSize = 512;
    static constexpr int kHop = static_cast<int>(kFrameSamples);
    static constexpr int kWindowFrames = 3;
    static constexpr int kWindowSize = kWindowFrames * kHop;
    static constexpr int kBins = kFftSize / 2 + 1;
    static constexpr int kFirstVoiceBin = 10;
    static constexpr int kLastVoiceBin = 128;

    using Complex = std::complex<float>;
    using Spectrum = std::array<Complex, kFftSize>;
    struct Covariance {
        float aa = 0.f;
        float bb = 0.f;
        Complex ab{};
    };
    struct Weights {
        Complex a{1.f};
        Complex b{};
    };

    static void Smooth(Covariance& state, const Covariance& value, float alpha);
    static Weights Solve(const Covariance& noise, const Covariance& target, float& confidence);
    void Transform(Spectrum& spectrum, bool inverse) const;
    void AddOverlap(Spectrum& spectrum, int offset);
    void ResetStatistics();
    Covariance BinCovariance(int bin) const;
    void Learn();
    void UpdateSpectrum(bool pair_usable, Learning learning);
    float UpdateCoherence(bool pair_usable, int lag);
    bool FilterBackground();
    std::optional<int> EstimateLag() const;
    int UpdateLag();
    float Secondary(int i) const;

    // Search up to 0.25 ms either side of the calibrated alignment.
    static constexpr int kMaxLag = 4;
    std::array<float, kMaxLag> secondary_tail_{};
    int lag_ = 0, candidate_lag_ = 0, confirmations_ = 0, lag_hold_ = 0;

    SpatialMode mode_;
    std::array<float, kWindowSize> window_{};
    std::array<Complex, kFftSize / 2> twiddles_{};
    std::array<unsigned, kFftSize> reverse_{};
    std::array<float, kWindowSize> primary_{};
    std::array<float, kWindowSize> secondary_{};
    std::array<float, kWindowSize> overlap_{};
    Spectrum packed_{};
    Spectrum synthesis_{};
    // At most two earlier windows overlap the next hop.
    std::array<std::array<Complex, kBins>, kWindowFrames - 1> pending_{};
    int pending_count_ = 0;
    int pending_next_ = 0;
    std::array<Complex, kBins> a_{}, b_{};
    std::array<Covariance, kBins> noise_{}, fast_{}, target_{};
    std::array<Weights, kBins> weights_{};
    int noise_frames_ = 0;
    int quiet_frames_ = 0;
    int quiet_window_hold_ = 0;
    int loud_frames_ = 0;
    bool ready_ = false;
    bool quiet_room_ = false;
    bool low_noise_ = false;
    bool initialized_ = false;
    bool directional_ = false;
    bool shared_voice_ = false;
    bool shared_detail_ = false;
    bool noisy_primary_ = false;
    float impulse_mix_ = 0.f;
    bool had_pair_ = false;
    // Signed preference for an individual speech input, independent of wake.
    float preference_ = 0.f;
    float quiet_bias_ = 0.f;
    float speech_mix_ = 0.f;
    float weak_mix_ = 0.f;
    float sum_mix_ = 0.f;
    float mvdr_mix_ = 0.f;
    int coherent_frames_ = 0;
    int clean_frames_ = 0;
    float reference_mix_ = 0.f;
};

}  // namespace tr_afe
