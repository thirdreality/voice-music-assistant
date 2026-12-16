
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>

#include <api/array_view.h>
#include <tr_afe/GainControl.h>

namespace webrtc { class AudioProcessing; class StreamConfig; }

namespace lva::audio {

class WebRtcProcessor {
   public:
    struct CaptureResult {
        bool apm_ok = false;
        bool playback_active = false;
        bool linear_valid = false;
        float wake_gain = 1.f;
        float speech_gain = 1.f;
    };

    WebRtcProcessor(int ns_level, bool aec_enabled);
    ~WebRtcProcessor();

    WebRtcProcessor(const WebRtcProcessor&)            = delete;
    WebRtcProcessor& operator=(const WebRtcProcessor&) = delete;

    void SetNoiseLevel(int ns_level);

    // AEC must run only during playback: otherwise the loopback ref is
    // just crosstalk and AEC3 gates near-end speech as echo. Main thread.
    void SetFarEndActive(bool active);

    // Sendspin playback; either source keeps AEC on.
    void SetExternalFarEndActive(bool active);
    struct CaptureOptions {
        int speech_boost_db = 0;
        bool render_hold = false;    // Hold gain across gaps in offline replay.
        bool chime_cleaned = false;  // Cue already handled by WakeChimeAec.
    };

    // Capture thread. The wake tap precedes Sendspin residual suppression.
    CaptureResult ProcessCapture(rtc::ArrayView<std::int16_t> mic,
                                 rtc::ArrayView<std::int16_t> wake,
                                 rtc::ArrayView<const std::int16_t> render,
                                 rtc::ArrayView<std::int16_t> linear,
                                 CaptureOptions options);
    void ResetCaptureGain() noexcept;

    // steady_clock ns until which the shadow detector is suppressed while
    // AEC3 converges after turning on. 0 = no guard.
    std::int64_t LinearGuardUntilNs() const noexcept {
        return linear_guard_until_ns_.load(std::memory_order_relaxed);
    }

    // Call after an xrun, when mic and ref are misaligned.
    void ResetEcho();

   private:
    void SetPlaybackSource(unsigned source, bool active) noexcept;

    // The following methods run with the APM lock held.
    void RebuildLocked();
    void ApplyConfigLocked(bool echo_on);
    void ReconcileGateLocked(bool playback_active);
    bool ProcessApmLocked(rtc::ArrayView<std::int16_t> mic, rtc::ArrayView<const std::int16_t> render);
    bool ReadLinearOutputLocked(rtc::ArrayView<std::int16_t> linear);

    // Capture thread vs. SetNoiseLevel() on the main thread.
    std::mutex apm_mutex_;

    int  ns_level_    = 0;
    bool aec_enabled_ = false;

    // Desired (main thread) vs. applied (capture thread) echo state.
    std::atomic<unsigned> playback_sources_{0};
    bool echo_on_applied_ = false;

    tr_afe::GainControl wake_gain_{tr_afe::GainControl::Target::kWake};
    tr_afe::GainControl speech_gain_{tr_afe::GainControl::Target::kSpeech};

    std::atomic<std::int64_t> linear_guard_until_ns_{0};

    webrtc::AudioProcessing* apm_ = nullptr;
    // Owns one reference on apm_ (taken in RebuildLocked()).
    // rebuild_count_ and last_reset_ feed the LVA_DIAG_LOG reset log only.
    unsigned rebuild_count_ = 0;
    std::chrono::steady_clock::time_point last_reset_{};
    std::unique_ptr<webrtc::StreamConfig> stream_cfg_;
};

}  // namespace lva::audio
