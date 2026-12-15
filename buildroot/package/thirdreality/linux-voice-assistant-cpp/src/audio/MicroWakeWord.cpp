#include "audio/MicroWakeWord.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <numeric>

#include <nlohmann/json.hpp>

#include "util/Log.h"

namespace lva::audio {

namespace {

constexpr const char* kTag = "wakeword";
constexpr int kMaxSlidingWindow = 256;
constexpr float kScoreLogFloor = 0.02f;
constexpr unsigned kScoreHeartbeat = 1000;

}  // namespace

MicroWakeWord::MicroWakeWord() = default;
MicroWakeWord::~MicroWakeWord() = default;

std::atomic<bool> MicroWakeWord::far_end_telemetry_{false};

std::unique_ptr<MicroWakeWord> MicroWakeWord::FromConfig(
    const std::filesystem::path& json_path) {
    std::ifstream f(json_path);
    if (!f) {
        LVA_LOGE(kTag, "cannot open config: %s", json_path.c_str());
        return nullptr;
    }
    nlohmann::json j;
    try {
        f >> j;
    } catch (const std::exception& e) {
        LVA_LOGE(kTag, "JSON parse failed for %s: %s",
                 json_path.c_str(), e.what());
        return nullptr;
    }

    auto out = std::make_unique<MicroWakeWord>();
    Config& cfg = out->cfg_;

    cfg.id        = json_path.stem().string();
    cfg.wake_word = j.value("wake_word", cfg.id);
    if (auto it = j.find("trained_languages"); it != j.end() && it->is_array()) {
        for (const auto& l : *it) {
            if (l.is_string()) cfg.trained_languages.push_back(l.get<std::string>());
        }
    }

    const std::string model_rel = j.value("model", cfg.id + ".tflite");
    cfg.model_path = json_path.parent_path() / model_rel;

    if (auto it = j.find("micro"); it != j.end() && it->is_object()) {
        if (auto p = it->find("sensitivity_cutoffs"); p != it->end() && p->is_array() &&
            p->size() == 3 && (*p)[0].is_number() && (*p)[1].is_number() && (*p)[2].is_number()) {
            const auto levels = p->get<std::array<float, 3>>();
            if (1 >= levels[0] && levels[0] >= levels[1] && levels[1] >= levels[2] && levels[2] > 0)
                cfg.sensitivity_cutoffs = levels;
        }
        if (auto p = it->find("probability_cutoff"); p != it->end() && p->is_number()) {
            cfg.probability_cutoff = p->get<float>();
        }
        if (auto p = it->find("sliding_window_size"); p != it->end() && p->is_number_integer()) {
            cfg.sliding_window_size = p->get<int>();
        }
    }
    cfg.sliding_window_size = std::clamp(cfg.sliding_window_size, 1, kMaxSlidingWindow);

    if (!out->runtime_.Ok()) {
        LVA_LOGE(kTag, "TFLite runtime not available: %s",
                 out->runtime_.LastError().c_str());
        return nullptr;
    }
    if (!out->runtime_.LoadModel(cfg.model_path.string())) {
        LVA_LOGE(kTag, "load %s failed: %s",
                 cfg.model_path.c_str(),
                 out->runtime_.LastError().c_str());
        return nullptr;
    }

    if (out->runtime_.InputCount() != 1 || out->runtime_.OutputCount() != 1) {
        LVA_LOGE(kTag, "%s: expected one input and one output", cfg.id.c_str());
        return nullptr;
    }
    const auto shape = out->runtime_.InputInfo(0).shape;
    if (shape.size() != 3 || shape[0] != 1 || shape[1] <= 0 ||
        shape[2] != static_cast<int>(MicroFeatures::kFeatureSize)) {
        LVA_LOGE(kTag, "%s: unexpected input shape (need [1, stride, %u])",
                 cfg.id.c_str(),
                 static_cast<unsigned>(MicroFeatures::kFeatureSize));
        return nullptr;
    }
    if (!out->runtime_.ResizeInput(0, shape)) {
        LVA_LOGE(kTag, "%s: failed to resize input: %s",
                 cfg.id.c_str(), out->runtime_.LastError().c_str());
        return nullptr;
    }

    // Validate the allocated buffers once. No shape allocations in the audio loop.
    const auto in_info = out->runtime_.InputInfo(0);
    const auto out_info = out->runtime_.OutputInfo(0);
    const auto quantized = [](const TfliteTensorInfo& t) {
        return (t.type == TfliteType::kInt8 || t.type == TfliteType::kUInt8) &&
               std::isfinite(t.quant.scale) && t.quant.scale > 0;
    };
    if (!quantized(in_info) || !quantized(out_info) || in_info.shape != shape ||
        in_info.byte_size != static_cast<std::size_t>(shape[1]) * MicroFeatures::kFeatureSize ||
        out_info.byte_size != 1) {
        LVA_LOGE(kTag, "%s: expected 8-bit quantized features and a single score", cfg.id.c_str());
        return nullptr;
    }
    out->stride_            = shape[1];
    out->input_scale_       = in_info.quant.scale;
    out->input_zero_point_  = in_info.quant.zero_point;
    out->output_scale_      = out_info.quant.scale;
    out->output_zero_point_ = out_info.quant.zero_point;
    out->input_signed_      = in_info.type == TfliteType::kInt8;
    out->output_signed_     = out_info.type == TfliteType::kInt8;
    out->features_buffer_.reserve(in_info.byte_size);
    out->quant_input_.resize(in_info.byte_size);

    LVA_LOGD(kTag,
             "loaded '%s' from %s (stride=%d cutoff=%.3f window=%d "
             "in_scale=%.6f in_zp=%d out_scale=%.6f out_zp=%d)",
             cfg.id.c_str(), cfg.model_path.c_str(),
             out->stride_, cfg.probability_cutoff, cfg.sliding_window_size,
             out->input_scale_, out->input_zero_point_,
             out->output_scale_, out->output_zero_point_);

    out->SetProbabilityCutoff(cfg.probability_cutoff);
    out->ok_ = true;
    return out;
}

void MicroWakeWord::Reset() {
    features_buffer_.clear();
    probabilities_.clear();
    last_prob_ = 0.0f;
}

float MicroWakeWord::InvokeOnce(const float* stride_features) {
    const float low = input_signed_ ? -128.f : 0.f;
    for (std::size_t i = 0; i < quant_input_.size(); ++i) {
        const float q = std::round(stride_features[i] / input_scale_
                                   + static_cast<float>(input_zero_point_));
        const int clamped = static_cast<int>(std::clamp(q, low, low + 255.f));
        quant_input_[i] = static_cast<std::uint8_t>(clamped);
    }

    if (!runtime_.CopyInput(0, quant_input_.data(), quant_input_.size())) {
        LVA_LOGW(kTag, "[%s] CopyInput failed: %s",
                 cfg_.id.c_str(), runtime_.LastError().c_str());
        return last_prob_;
    }
    if (!runtime_.Invoke()) {
        LVA_LOGW(kTag, "[%s] Invoke failed: %s",
                 cfg_.id.c_str(), runtime_.LastError().c_str());
        return last_prob_;
    }
    std::uint8_t score = 0;
    if (!runtime_.CopyOutput(0, &score, sizeof(score))) {
        LVA_LOGW(kTag, "[%s] CopyOutput failed: %s",
                 cfg_.id.c_str(), runtime_.LastError().c_str());
        return last_prob_;
    }

    const int q = output_signed_ ? static_cast<std::int8_t>(score) : score;
    const float prob = (static_cast<float>(q)
                        - static_cast<float>(output_zero_point_))
                       * output_scale_;
    last_prob_ = prob;
    return prob;
}

bool MicroWakeWord::Process(const float* frames,
                            std::size_t frame_count,
                            float* out_last_prob, bool* requires_verification) {
    const auto threshold = cutoff_live_.load(std::memory_order_relaxed);
    bool detected = false;
    bool ordinary_hit = false;
    if (!ok_) return false;

    const std::size_t target = static_cast<std::size_t>(stride_) * MicroFeatures::kFeatureSize;
    for (std::size_t f = 0; f < frame_count; ++f) {
        features_buffer_.insert(
            features_buffer_.end(),
            frames + f * MicroFeatures::kFeatureSize,
            frames + (f + 1) * MicroFeatures::kFeatureSize);

        if (features_buffer_.size() < target) continue;

        const float prob = InvokeOnce(features_buffer_.data());
        features_buffer_.clear();

        probabilities_.push_back(prob);
        if (static_cast<int>(probabilities_.size()) > cfg_.sliding_window_size) {
            probabilities_.pop_front();
        }

        if (static_cast<int>(probabilities_.size()) < cfg_.sliding_window_size) {
            continue;  // window not yet full
        }

        const float mean = std::accumulate(
                              probabilities_.begin(),
                              probabilities_.end(), 0.0f)
                          / static_cast<float>(probabilities_.size());
        const float cutoff = threshold.cutoff;

        const bool hit = mean > cutoff;
        detected |= hit;
        ordinary_hit |= hit && mean > threshold.ordinary;

        if (lva::log::GetLevel() != lva::log::Level::kDebug) continue;
        // Keep a sparse heartbeat even when the room is quiet.
        const bool quiet = !hit && prob < kScoreLogFloor && mean < kScoreLogFloor;
        const bool heartbeat = ++score_log_counter_ % kScoreHeartbeat == 0;
        if (quiet && !heartbeat) continue;

        LVA_LOGD(kTag, "[%s/%s] far_end=%d score raw=%.3f mean=%.3f cutoff=%.3f%s%s",
                 source_tag_.empty() ? "?" : source_tag_.c_str(), cfg_.id.c_str(),
                 far_end_telemetry_.load(std::memory_order_relaxed) ? 1 : 0,
                 prob, mean, cutoff, hit ? " DETECTED" : "", quiet ? " (heartbeat)" : "");
    }

    if (out_last_prob) *out_last_prob = last_prob_;
    if (requires_verification) *requires_verification = detected && !ordinary_hit;
    return detected;
}

}  // namespace lva::audio
