#pragma once

#include <array>
#include <complex>

#include "tr_afe/Frontend.h"

namespace tr_afe {

using FloatFrame = std::array<float, kFrameSamples>;

class Beamformer {
public:
    explicit Beamformer(SpatialMode mode);
    void Reset();
    bool Process(const FloatFrame& primary, const FloatFrame& secondary,
                 bool freeze, bool pair_usable, bool primary_usable,
                 FloatFrame& beam, FloatFrame& reference);

private:
    static constexpr int kFftSize = 512;
    static constexpr int kHop = static_cast<int>(kFrameSamples);
    static constexpr int kWindowSize = 3 * kHop;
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
    void ResetStatistics();
    void Learn();

    SpatialMode mode_;
    std::array<float, kWindowSize> window_{};
    std::array<Complex, kFftSize / 2> twiddles_{};
    std::array<unsigned, kFftSize> reverse_{};
    std::array<float, kWindowSize> primary_{};
    std::array<float, kWindowSize> secondary_{};
    std::array<float, kWindowSize> overlap_{};
    Spectrum packed_{};
    Spectrum synthesis_{};
    std::array<Complex, kBins> a_{}, b_{};
    std::array<Covariance, kBins> noise_{}, fast_{}, target_{};
    std::array<Weights, kBins> weights_{};
    int noise_frames_ = 0;
    int loud_frames_ = 0;
    bool ready_ = false;
    bool had_pair_ = false;
    float mix_ = 0.f;
    float reference_mix_ = 0.f;
};

}  // namespace tr_afe
