
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "audio/PcmRingBuffer.h"

#include <tr_afe/Frontend.h>

namespace lva::audio {

class WebRtcProcessor;
class AfeTestCapture;

// True while the speaker itself is playing (music, speech or announcements).
inline std::atomic<bool> g_speaker_playing{false};

class AudioCapture {
   public:
    enum class Backend {
        kPulse,   // PulseAudio source
        kAlsa,    // alsa-lib direct (required for hardware-loopback AEC)
    };

    struct Options {
        Backend backend = Backend::kPulse;

        std::string source;

        // hw:0,4: ch1/ch2 = mic, ch3/ch4 = codec loopback ref.
        std::string alsa_device   = "hw:0,4";
        unsigned    alsa_channels = 4;
        unsigned    mic_channel   = 0;   // 0-based mic channel

        // 0-based AEC reference channels. Two >=0 → downmixed to mono;
        // second = -1 → single-channel ref; first = -1 → AEC disabled.
        std::array<int, 2> ref_channels = {2, 3};
        std::optional<tr_afe::Config> afe;
        std::filesystem::path test_capture_dir;
        unsigned test_capture_seconds = 60;

        // alsa: period size, must equal the WebRTC frame (160).
        std::size_t frames_per_read = 160;

        std::uint32_t buffer_latency_us = 100'000;
    };

    AudioCapture(const Options& opts, PcmRingBuffer& ring);
    ~AudioCapture();

    AudioCapture(const AudioCapture&)            = delete;
    AudioCapture& operator=(const AudioCapture&) = delete;

    void AddTap(PcmRingBuffer& ring);

    // Primary wake stream, before speech residual suppression.
    void AddWakeTap(PcmRingBuffer& ring);

    // Linear-AEC output; only while AEC is active.
    bool SupportsLinearWake() const {
        if (opts_.backend != Backend::kAlsa || opts_.ref_channels[0] < 0) return false;
        return !opts_.afe || (opts_.afe->has_reference && opts_.afe->linear_wake);
    }
    void AddLinearWakeTap(PcmRingBuffer& ring);

    void SetProcessor(WebRtcProcessor* processor);
    void SetSpeechBoostDb(int db) { speech_boost_db_.store(db, std::memory_order_relaxed); }
    void SetAfeNoiseLevel(int noise);
    // Publish a single player snapshot for the next capture frame.
    enum class Playback { kIdle, kPlaying, kWakeChime };
    void SetPlayback(Playback playback) { playback_.store(playback, std::memory_order_relaxed); }
    void SetMicMuted(bool muted);

    bool Start();

    void Stop();

    // Main loop handles the gap on its consumers before recording resumes.
    bool Interrupted() const { return interrupted_.load(std::memory_order_acquire); }
    void AcknowledgeInterruption() { interrupted_.store(false, std::memory_order_release); }

    bool IsRunning() const noexcept {
        return running_.load(std::memory_order_relaxed);
    }

    std::uint64_t DroppedFrames() const noexcept {
        return dropped_samples_.load(std::memory_order_relaxed);
    }

    std::uint64_t SamplesCaptured() const noexcept {
        return samples_captured_.load(std::memory_order_relaxed);
    }

   private:
    void CaptureLoop(std::uint64_t epoch);
    bool OpenAlsa();
    void ThreadLoopPulse(std::uint64_t epoch);
    void ThreadLoopAlsa(std::uint64_t epoch);

    std::optional<PcmRingBuffer::CaptureRange> PublishSpeech(
        const std::int16_t* speech, const std::int16_t* raw, std::size_t n);

    Options                  opts_;
    PcmRingBuffer&           ring_;
    std::vector<std::int16_t> interleaved_speech_;
    std::vector<PcmRingBuffer*> taps_;
    std::vector<PcmRingBuffer*> wake_taps_;
    std::vector<PcmRingBuffer*> linear_wake_taps_;
    WebRtcProcessor*         processor_ = nullptr;
    std::unique_ptr<WebRtcProcessor> bypass_processor_;
    std::unique_ptr<tr_afe::Frontend> frontend_;
    std::unique_ptr<AfeTestCapture> test_capture_;
    std::atomic<int> speech_boost_db_{0};
    std::atomic<Playback> playback_{Playback::kIdle};
    std::atomic<int> afe_noise_{0};
    // Odd epochs are muted. Each edge invalidates both in-flight samples and
    // the backend's queued input, even if two edges occur between reads.
    std::atomic<std::uint64_t> mic_epoch_{0};
    std::mutex publication_mutex_;
    bool test_take_started_ = false;

    void*                    alsa_handle_ = nullptr;

    std::thread              thread_;
    std::atomic<bool>        interrupted_{false};
    bool                     read_frames_ = false;
    std::atomic<bool>        running_{false};
    std::atomic<bool>        stop_requested_{false};
    std::atomic<std::uint64_t> samples_captured_{0};

    std::atomic<std::uint64_t> dropped_samples_{0};
    std::uint64_t            last_drop_log_at_ = 0;
};

}  // namespace lva::audio
