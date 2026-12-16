#include "audio/WebRtcProcessor.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>

#include "modules/audio_processing/include/audio_processing.h"
#include "rtc_base/ref_count.h"

#include "util/Log.h"
#ifdef LVA_DIAG_LOG
#include "util/MemProbe.h"
#endif

namespace lva::audio {

namespace {

constexpr const char* kTag = "webrtc";
using tr_afe::kFrameSamples;
using tr_afe::kSampleRate;

constexpr unsigned kMpvPlayback = 1;
constexpr unsigned kSendspinPlayback = 2;

// Conservative post-AEC residual suppression. The ref is much hotter than
// the mic, so match on normalized correlation, not level.
constexpr double kResidualMinRefRms  = 120.0;
constexpr double kResidualMinAbsCorr = 0.30;
constexpr double kResidualStrength   = 0.70;
constexpr double kResidualMaxCoeff   = 0.12;

// Suppress the shadow wake detector this long after the echo canceller
// turns on, while AEC3 converges and its linear output is still dirty.
constexpr std::int64_t kLinearResumeGuardNs = 1'500'000'000LL;

::webrtc::AudioProcessing::Config::NoiseSuppression::Level
ToNsLevel(int n) {
    using L = ::webrtc::AudioProcessing::Config::NoiseSuppression::Level;
    switch (n) {
        case 1:  return L::kLow;
        case 2:  return L::kModerate;
        case 3:  return L::kHigh;
        case 4:  return L::kVeryHigh;
        default: return L::kModerate;  // unused if disabled
    }
}

}  // namespace

WebRtcProcessor::WebRtcProcessor(int ns_level, bool aec_enabled)
    : ns_level_(ns_level),
      aec_enabled_(aec_enabled) {
    stream_cfg_ = std::make_unique<::webrtc::StreamConfig>(
        kSampleRate, /*num_channels=*/1, /*has_keyboard=*/false);
    std::lock_guard<std::mutex> lk(apm_mutex_);
    RebuildLocked();
}

WebRtcProcessor::~WebRtcProcessor() {
    std::lock_guard<std::mutex> lk(apm_mutex_);
    if (apm_ != nullptr) {
        apm_->Release();
    }
}

void WebRtcProcessor::SetNoiseLevel(int ns_level) {
    std::lock_guard<std::mutex> lk(apm_mutex_);
    if (ns_level == ns_level_) return;
    ns_level_  = ns_level;
    LVA_LOGD(kTag, "noise level updated: ns=%d aec=%d", ns_level_, aec_enabled_ ? 1 : 0);
    RebuildLocked();
}

void WebRtcProcessor::SetFarEndActive(bool active) {
    SetPlaybackSource(kMpvPlayback, active);
}

void WebRtcProcessor::SetExternalFarEndActive(bool active) {
    SetPlaybackSource(kSendspinPlayback, active);
}

void WebRtcProcessor::SetPlaybackSource(unsigned source, bool active) noexcept {
    if (active) playback_sources_.fetch_or(source, std::memory_order_relaxed);
    else playback_sources_.fetch_and(~source, std::memory_order_relaxed);
}

void WebRtcProcessor::ApplyConfigLocked(bool echo_on) {
    if (apm_ == nullptr) return;

    ::webrtc::AudioProcessing::Config cfg;
    if (aec_enabled_ && echo_on) {
        cfg.echo_canceller.enabled = true;
        cfg.echo_canceller.mobile_mode = false;

        cfg.echo_canceller.export_linear_aec_output = true;

        cfg.echo_canceller.enforce_high_pass_filtering = true;
        cfg.high_pass_filter.enabled = true;  // aids AEC convergence
    }
    // NS is disabled while AEC is active.
    if (ns_level_ > 0 && !echo_on) {
        cfg.noise_suppression.enabled = true;
        cfg.noise_suppression.level = ToNsLevel(ns_level_);
    }
    apm_->ApplyConfig(cfg);
    echo_on_applied_ = echo_on;

    // A new or reset AEC3 instance needs time to converge before linear wake.
    std::int64_t linear_guard = 0;
    if (echo_on) {
        const auto now = std::chrono::steady_clock::now().time_since_epoch();
        linear_guard = std::chrono::duration_cast<std::chrono::nanoseconds>(now).count()
                       + kLinearResumeGuardNs;
    }
    linear_guard_until_ns_.store(linear_guard, std::memory_order_relaxed);
}

void WebRtcProcessor::ReconcileGateLocked(bool playback_active) {
    const bool want_echo = aec_enabled_ && playback_active;
    if (want_echo != echo_on_applied_) {
        ApplyConfigLocked(want_echo);
        LVA_LOGD(kTag, "echo canceller %s (far-end %s)%s",
                 echo_on_applied_ ? "enabled" : "disabled",
                 want_echo ? "active" : "idle",
                 echo_on_applied_ ? " [linear guard armed 1500 ms]" : "");
    }
}

void WebRtcProcessor::RebuildLocked() {
    if (apm_ != nullptr) {
        apm_->Release();
        apm_ = nullptr;
    }

    auto* apm = ::webrtc::AudioProcessingBuilder().Create();
    if (apm == nullptr) {
        LVA_LOGE(kTag, "AudioProcessingBuilder::Create() returned null");
        return;
    }
    // A new RefCountedObject starts at refcount 0 (see rtc_base/ref_count.h):
    // the creator must AddRef() it. Without this, Release() below drops the
    // count to -1 and never deletes, leaking a whole AEC3 instance per rebuild.
    apm->AddRef();
    apm_ = apm;
    ++rebuild_count_;

    ApplyConfigLocked(aec_enabled_ && playback_sources_.load(std::memory_order_relaxed) != 0);

    LVA_LOGD(kTag,
             "initialized (aec_cfg=%d, echo_on=%d, ns=%d, hpf=%d)",
             aec_enabled_ ? 1 : 0,
             echo_on_applied_ ? 1 : 0,
             ns_level_,
             echo_on_applied_ ? 1 : 0);
}

namespace {

void SuppressSendspinResidual(rtc::ArrayView<std::int16_t> mic,
                              rtc::ArrayView<const std::int16_t> render) {
    for (std::size_t off = 0; off < mic.size(); off += kFrameSamples) {
        double sum_m2 = 0.0, sum_r2 = 0.0, sum_mr = 0.0;
        for (std::size_t i = off; i < off + kFrameSamples; ++i) {
            const double m = mic[i];
            const double r = render[i];
            sum_m2 += m * m;
            sum_r2 += r * r;
            sum_mr += m * r;
        }

        const double ref_rms = std::sqrt(sum_r2 / kFrameSamples);
        if (ref_rms < kResidualMinRefRms || sum_m2 <= 1.0) continue;
        const double corr = sum_mr / std::sqrt(sum_m2 * sum_r2);
        if (std::abs(corr) < kResidualMinAbsCorr) continue;
        const double coefficient = kResidualStrength *
            std::clamp(sum_mr / sum_r2, -kResidualMaxCoeff, kResidualMaxCoeff);
        for (std::size_t i = off; i < off + kFrameSamples; ++i) {
            const double cleaned = mic[i] - coefficient * render[i];
            mic[i] = static_cast<std::int16_t>(
                std::lround(std::clamp(cleaned, -32768.0, 32767.0)));
        }
    }
}

}  // namespace

WebRtcProcessor::CaptureResult WebRtcProcessor::ProcessCapture(
    rtc::ArrayView<std::int16_t> mic, rtc::ArrayView<std::int16_t> wake,
    rtc::ArrayView<const std::int16_t> render, rtc::ArrayView<std::int16_t> linear,
    CaptureOptions options) {
    CaptureResult result;
    if (wake.size() != mic.size() || (!render.empty() && render.size() != mic.size())) {
        LVA_LOGE(kTag, "capture, wake and render sample counts differ");
        return result;
    }

    bool suppress_residual = false;
    {
        // Use one playback snapshot for both the echo and gain decisions.
        std::lock_guard<std::mutex> lk(apm_mutex_);
        const auto sources = playback_sources_.load(std::memory_order_relaxed);
        const bool playback = sources != 0;
        result.playback_active = playback || options.render_hold || options.chime_cleaned;
        // Running AEC3 again on the cleaned cue can erase near-end speech.
        ReconcileGateLocked(playback && !options.chime_cleaned);
        result.apm_ok = ProcessApmLocked(mic, render);
        if (result.apm_ok && echo_on_applied_) {
            result.linear_valid = ReadLinearOutputLocked(linear);
            suppress_residual = (sources & kSendspinPlayback) != 0 && !render.empty();
        }
    }

    std::copy(mic.begin(), mic.end(), wake.begin());
    if (suppress_residual) SuppressSendspinResidual(mic, render);
    result.wake_gain = wake_gain_.Process(wake.data(), wake.size(), result.playback_active);
    speech_gain_.SetSpeechBoostDb(options.speech_boost_db);
    result.speech_gain = speech_gain_.Process(mic.data(), mic.size(), result.playback_active);
    return result;
}

void WebRtcProcessor::ResetCaptureGain() noexcept {
    wake_gain_.Reset();
    speech_gain_.Reset();
}

bool WebRtcProcessor::ReadLinearOutputLocked(rtc::ArrayView<std::int16_t> output) {
    if (output.size() != kFrameSamples) return false;

    std::array<std::array<float, kFrameSamples>, 1> linear{};
    const auto view = rtc::ArrayView<std::array<float, kFrameSamples>>(linear.data(), linear.size());
    if (!apm_->GetLinearAecOutput(view)) return false;

    // WebRTC exports this tap in FloatS16 units.
    for (std::size_t i = 0; i < output.size(); ++i) {
        const float sample = std::clamp(linear[0][i], -32768.0f, 32767.0f);
        output[i] = static_cast<std::int16_t>(std::lround(sample));
    }
    return true;
}

void WebRtcProcessor::ResetEcho() {
    std::lock_guard<std::mutex> lk(apm_mutex_);
    if (!aec_enabled_) return;
    LVA_LOGD(kTag, "resetting echo canceller");
#ifdef LVA_DIAG_LOG
    const bool debug = lva::log::GetLevel() == lva::log::Level::kDebug;
    const long rss_before = debug ? lva::memprobe::ReadRssAnonKb() : -1;
#endif
    RebuildLocked();
#ifdef LVA_DIAG_LOG
    if (!debug || !apm_) return;
    const auto now = std::chrono::steady_clock::now();
    const auto since_last_ms = last_reset_ == std::chrono::steady_clock::time_point{}
        ? -1 : std::chrono::duration_cast<std::chrono::milliseconds>(now - last_reset_).count();
    last_reset_ = now;
    LVA_LOGD(kTag, "echo canceller rebuilt: rebuilds=%u since_last=%lld ms RssAnon=%ld -> %ld kB",
             rebuild_count_, static_cast<long long>(since_last_ms), rss_before,
             lva::memprobe::ReadRssAnonKb());
#endif
}

bool WebRtcProcessor::ProcessApmLocked(rtc::ArrayView<std::int16_t> mic,
                                        rtc::ArrayView<const std::int16_t> render) {
    if (apm_ == nullptr) return false;
    if (mic.empty()) return true;
    if (mic.size() % kFrameSamples != 0) {
        LVA_LOGE(kTag, "capture: %zu samples is not a multiple of %zu", mic.size(), kFrameSamples);
        return false;
    }
    if (!echo_on_applied_ && ns_level_ == 0) return true;

    tr_afe::PcmFrame render_scratch;
    for (std::size_t off = 0; off < mic.size(); off += kFrameSamples) {
        if (echo_on_applied_ && !render.empty()) {
            const int err = apm_->ProcessReverseStream(
                render.data() + off, *stream_cfg_, *stream_cfg_, render_scratch.data());
            if (err != ::webrtc::AudioProcessing::kNoError) {
                LVA_LOGE(kTag, "ProcessReverseStream failed: %d", err);
                return false;
            }
        }
        // Mic and render are captured in the same ALSA period.
        if (echo_on_applied_) apm_->set_stream_delay_ms(0);
        const int err = apm_->ProcessStream(
            mic.data() + off, *stream_cfg_, *stream_cfg_, mic.data() + off);
        if (err != ::webrtc::AudioProcessing::kNoError) {
            LVA_LOGE(kTag, "ProcessStream failed: %d", err);
            return false;
        }
    }
    return true;
}

}  // namespace lva::audio
