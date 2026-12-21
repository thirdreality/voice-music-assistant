
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <google/protobuf/message_lite.h>
#include <map>
#include <string>
#include <vector>

#include "audio/ExternalWakeWord.h"
#include "audio/WakeSelection.h"

namespace lva::audio    { class WakePrefix; class WakeWordEngine; class PcmRingBuffer; class IAudioPlayer; class ITextToSpeech; class MicroWakeWord; class OpenWakeWord; }
namespace lva::state    { class ServerState; }

namespace lva::satellite {

class LocalStt;
class LocalTts;

// On-device STT/TTS; HA only resolves the intent via conversation.process.
// Pointers are non-owning.
struct LocalVoiceConfig {
    LocalStt*                  stt = nullptr;
    LocalTts*                 tts = nullptr;
    std::string conversation_agent;  // empty = HA default
    std::string language = "en";
};

class Satellite {
   public:
    Satellite(lva::state::ServerState& state,
              lva::audio::PcmRingBuffer& mic_ring,
              lva::audio::WakeWordEngine& engine,
              lva::audio::IAudioPlayer* announce_player,
              lva::audio::IAudioPlayer& music_player,
              std::function<void(double)> duck_sendspin,
              std::function<bool()> sendspin_playing = {});
    ~Satellite();

    Satellite(const Satellite&)            = delete;
    Satellite& operator=(const Satellite&) = delete;

    void OnWakeDetected(const std::string& model_id, float prob,
                        std::optional<std::size_t> capture_end = std::nullopt,
                        bool requires_verification = false);

    void OnStopDetected();

    void OnTapPressed();
    void SetForegroundPlaying(bool active);
    bool WakeSoundPending() const { return wake_sound_pending_.load(std::memory_order_acquire); }
    bool AbortSpeechIfSpeaking();
    void PrepareForMediaAnnouncement();
    bool OwnsAnnouncePlayback() const;

    bool HandleMessage(std::uint32_t msg_type_id,
                       const ::google::protobuf::MessageLite& msg);

    void OnLoopTick();
    bool WakeConfigurationBusy() const { return wake_configuration_.valid(); }

    void OnDisconnected();
    void OnVoiceUnsubscribed();
    void SetWakePrefix(audio::WakePrefix* prefix) { wake_prefix_ = prefix; }
    void SetShadowWakeEngine(lva::audio::WakeWordEngine* shadow) { shadow_engine_ = shadow; }

    void CancelMicrophoneInput();
    void OnMicMuted() { CancelMicrophoneInput(); }

    // Call once at startup, before the first wake.
    void EnableLocalVoice(LocalVoiceConfig cfg);
    // Shutdown path: cancel jobs/files before the borrowed engines go away.
    void StopLocalVoice();

    // No voice turn, reply or timer in progress.
    bool IsIdle() const;
    void RefreshWakeCutoffs();

   private:
    struct PendingWake {
        std::string model_id;
        float       prob = 0.0f;
        std::size_t capture_position = 0;
        bool aligned_capture_position = false;
        bool requires_verification = false;
        std::chrono::steady_clock::time_point detected_at{};
    };

    void StartPipeline(const PendingWake& wake);
    void OpenStreamToHa(const std::string& wake_word_phrase, const PendingWake& wake,
                        std::uint32_t wake_audio_bytes, bool playback_at_wake);
    std::string WakeWordPhraseFor(const std::string& model_id) const;
    void StopAudioStreaming();
    // Open the mic and ask HA to start listening (continued conversation).
    void BeginListening();
    // True if scheduled now or already waiting for the settle timer.
    bool ScheduleContinuedListening(const char* reason);
    void PumpAudioToHa();
    void DiscardHaEventsForAnnouncement();
    bool IgnoreHaEventAfterAnnouncement(int event_type);
    void OnVoiceEvent(int event_type,
                      const std::vector<std::pair<std::string, std::string>>& data);
    void PlayTts();
    void FinishSpeech(bool success);
    bool PlayForeground(const std::string& media, std::function<void(bool)> done = {});
    void StopForeground();
    void PlayAnnounce(const std::string& media_id,
                      const std::string& preannounce_media_id,
                      const std::string& text,
                      bool start_conversation);

    // Local voice backend; main thread only.
    // Keep HA's answer on its own Assist run. New wakes use the configured backend.
    bool ha_question_prompt_ = false;
    bool ha_question_answer_ = false;
    // A refused ask_question must close HA's pending answer future without sending PCM.
    bool declining_question_ = false;
    std::chrono::steady_clock::time_point decline_deadline_{};
    void DeclineHaQuestion(bool already_requested = false);
    bool UseLocalInput() const { return LocalVoiceEnabled() && !ha_question_answer_; }
    bool LocalVoiceEnabled() const { return local_.stt != nullptr; }
    void BeginLocalListening(bool include_wake_audio = false, bool guard_wake_chime = false);
    void PollLocalVoice();
    void SendConversationRequest(const std::string& text);
    void OnActionResponse(std::uint32_t call_id, bool success,
                          const std::string& error_message,
                          const std::string& response_data);
    void PollLocalTts();
    void CancelLocalTts(bool timed_out = false);
    void PlayAnnouncementMedia(const std::string& media_id,
                               const std::string& preannounce_media_id);
    void SpeakLocal(const std::string& text);
    void FinishLocalTurn();
    void CancelLocalTurn();

    void ProcessStopDetected();

    // HA pipeline watchdog; main thread only.
    void ArmHaWatchdog(std::chrono::steady_clock::duration timeout);
    void DisarmHaWatchdog() {
        ha_deadline_ = {};
        ha_wait_deadline_ = {};
        ha_last_audio_at_ = {};
        ha_user_speaking_ = false;
    }
    void CheckHaWatchdog();
    void ResetHaPipeline(const char* reason, bool notify_ha = true);

    void StartTimerRing(const std::string& timer_id);
    void StopTimerRing();
    void OnTimerSoundEof(bool success);
    void Duck();
    void Unduck();
    void UpdateMusicDucking();

    void EndCheckedWake(const char* reason, bool accepted, bool notify_ha = true);

    lva::audio::IAudioPlayer* music_player_;
    std::function<void(double)> duck_sendspin_;
    std::function<bool()> sendspin_playing_;
    lva::state::ServerState&    state_;
    lva::audio::PcmRingBuffer&  mic_ring_;
    lva::audio::WakeWordEngine& engine_;
    lva::audio::IAudioPlayer*   announce_player_ = nullptr;

    // Primary and shadow detectors can report concurrently. Keep the first
    // detection and its audio marker together until the main loop takes it.
    std::mutex pending_wake_mutex_;
    std::optional<PendingWake> pending_wake_;
    std::chrono::steady_clock::time_point wake_detected_at_{};
    bool first_audio_pending_ = false;
    std::optional<std::uint64_t> wake_audio_subscription_revision_;
    std::chrono::steady_clock::time_point wake_verification_deadline_{};

    std::atomic<bool> pending_stop_{false};

    // Atomic: also touched from the wake-word thread and the mute path.
    std::atomic<bool> is_streaming_audio_{false};
    std::atomic<bool> pipeline_active_{false};
    std::atomic<bool> continue_conversation_{false};
    std::atomic<bool> speech_active_{false};
    std::function<bool(bool, bool)> speech_receipt_;
    std::chrono::steady_clock::time_point question_answer_at_{};
    std::atomic<bool> wake_sound_pending_{false};
    std::atomic<bool> tap_started_during_speech_{false};
    std::atomic<bool> tap_down_pending_{false};
    std::uint64_t foreground_playback_ = 0;  // main loop, including player completions
    std::string tts_url_;
    bool   tts_played_         = false;
    // Only multi-wake configurations need a phrase to route HA follow-ups.
    std::string active_wake_phrase_;
    std::chrono::steady_clock::time_point ha_phrase_ready_at_{};
    bool buffering_followup_ = false;

    std::atomic<std::int64_t> continue_listen_at_ns_{0};

    // Reset the turn if HA sends no voice event before this time.
    std::chrono::steady_clock::time_point ha_deadline_{};

    // Bound waiting for speech onset / transcription, not utterance length.
    // Repeated HA events must not postpone a pending wait.
    std::chrono::steady_clock::time_point ha_wait_deadline_{};
    std::chrono::steady_clock::time_point ha_last_audio_at_{};
    // Local event receipt times, never mixed with timestamps from HA.
    std::chrono::steady_clock::time_point ha_vad_end_at_{};
    std::chrono::steady_clock::time_point ha_stt_end_at_{};
    bool ha_audio_delivered_ = false;
    bool ha_user_speaking_ = false;  // main thread; HA VAD_START to VAD_END
    bool ha_run_started_ = false;
    enum class AnnouncementHaEvents { kNormal, kWaitForRequest, kWaitForRunStart };
    AnnouncementHaEvents announcement_ha_events_ = AnnouncementHaEvents::kNormal;

    bool                                  timer_ringing_ = false;
    std::string                           ringing_timer_id_;
    std::chrono::steady_clock::time_point timer_ring_start_{};

    bool voice_ducked_ = false;
    bool foreground_playing_ = false;
    double ducking_level_ = 0.0;  // 0 = ordinary level, 1 = full attenuation
    std::chrono::steady_clock::time_point release_started_{};

    std::atomic<std::int64_t> refractory_until_ns_{0};

    std::atomic<std::int64_t> stop_guard_until_ns_{0};

    std::map<std::string, lva::audio::ExternalWakeWordInfo>
        external_wake_words_;

    enum class LocalPhase { kIdle, kListening, kWaitingIntent };
    LocalVoiceConfig local_;
    LocalPhase       local_phase_       = LocalPhase::kIdle;
    std::uint32_t    next_call_id_      = 1;
    std::uint32_t    pending_call_id_   = 0;
    std::chrono::steady_clock::time_point intent_deadline_{};
    std::string      conversation_id_;
    // Local reply playing: do not send AnnounceFinished to HA.
    bool             local_speech_      = false;
    struct PendingTts {
        std::uint64_t generation;
        std::string fallback_media_id;
        std::string preannounce_media_id;
        // Renewed only by actual model/chunk progress, not wall-clock polling.
        std::chrono::steady_clock::time_point deadline;
    };
    std::optional<PendingTts> pending_tts_;
    std::string tts_playback_path_;

    bool PlaybackActive() const;
    bool VerificationRequested() const;
    lva::audio::WakeMode CurrentWakeMode() const;
    lva::audio::WakeMode wake_mode_ = lva::audio::WakeMode::kIdle;
    audio::WakePrefix* wake_prefix_ = nullptr;
    lva::audio::WakeWordEngine* shadow_engine_ = nullptr;
    struct WakeConfigurationResult {
        lva::audio::WakeSelection selection;
        int failures = 0;
    };
    std::future<WakeConfigurationResult> wake_configuration_;
    std::atomic<bool> wake_configuration_cancel_{false};
    std::uint64_t wake_configuration_generation_ = 0;
    std::optional<std::vector<std::string>> next_wake_configuration_;
    std::unique_ptr<::google::protobuf::MessageLite> deferred_configuration_request_;
    void PollWakeConfiguration();
    void ApplyWakeConfiguration(WakeConfigurationResult result);
};

}  // namespace lva::satellite
