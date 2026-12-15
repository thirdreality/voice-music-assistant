
#pragma once

#include <array>
#include <atomic>
#include <optional>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "audio/MicroFeatures.h"
#include "audio/TfliteRuntime.h"
#include "audio/WakeThreshold.h"

namespace lva::audio {

class MicroWakeWord {
   public:
    struct Config {
        std::string id;
        std::string wake_word;        // e.g. "Okay Nabu"
        std::vector<std::string> trained_languages;

        std::filesystem::path model_path;

        // Initial value; the live threshold is cutoff_live_.
        float    probability_cutoff   = 0.85f;
        int      sliding_window_size  = 5;
        std::optional<std::array<float, 3>> sensitivity_cutoffs;
    };

    MicroWakeWord();
    ~MicroWakeWord();

    MicroWakeWord(const MicroWakeWord&)            = delete;
    MicroWakeWord& operator=(const MicroWakeWord&) = delete;

    static std::unique_ptr<MicroWakeWord> FromConfig(
        const std::filesystem::path& json_path);

    bool Ok() const noexcept { return ok_; }

    const Config& config() const noexcept { return cfg_; }

    // Tags score logs (post_apm / linear_aec).
    void SetSourceTag(const std::string& tag) { source_tag_ = tag; }

    // Log annotation only; does not affect detection.
    static void SetFarEndTelemetry(bool active) {
        far_end_telemetry_.store(active, std::memory_order_relaxed);
    }

    void SetProbabilityCutoff(float v) noexcept { SetProbabilityCutoff(v, v); }
    void SetProbabilityCutoff(float v, float ordinary) noexcept {
        cutoff_live_.store({v, ordinary}, std::memory_order_relaxed);
    }
    float ProbabilityCutoff() const noexcept {
        return cutoff_live_.load(std::memory_order_relaxed).cutoff;
    }

    bool Process(const float* frames,
                 std::size_t frame_count,
                 float* out_last_prob = nullptr, bool* requires_verification = nullptr);

    void Reset();

    float LastProbability() const noexcept { return last_prob_; }

   private:
    float InvokeOnce(const float* stride_features);

    Config cfg_;
    std::string source_tag_;
    bool   ok_ = false;

    // Set on the main thread, read on the wake-word thread.
    std::atomic<WakeThreshold> cutoff_live_{{0.85f, 0.85f}};

    TfliteRuntime runtime_;

    int      stride_                = 3;     // input shape [1, stride, 40]
    float    input_scale_           = 0.0f;
    int      input_zero_point_      = 0;
    float    output_scale_          = 0.0f;
    int      output_zero_point_     = 0;
    bool     input_signed_          = false;
    bool     output_signed_         = false;

    std::vector<float>   features_buffer_;
    std::vector<std::uint8_t> quant_input_;

    std::deque<float>    probabilities_;

    float last_prob_ = 0.0f;

    // Per instance, or the heartbeat fires for only one model.
    unsigned int score_log_counter_ = 0;

    static std::atomic<bool> far_end_telemetry_;
};

}  // namespace lva::audio
