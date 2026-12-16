
#pragma once

#include <atomic>
#include <chrono>
#include <optional>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <google/protobuf/message_lite.h>

#include "app/Defaults.h"
#include "audio/HaAudioGain.h"
#include "audio/WakeCutoffs.h"
#include "entities/Entity.h"
#include "state/Preferences.h"
#include "state/PreferencesWriter.h"
#include "tr/NetworkPolicy.h"

namespace lva::state {

class ServerState {
   public:
    explicit ServerState(std::filesystem::path network_policy_path = "/data/conf/network.json")
        : network_policy(std::move(network_policy_path)) {}
    lva::tr::NetworkPolicy network_policy;
    std::string name;            // e.g. "3RSPK-A8E291152F53"
    std::string friendly_name;   // human-readable fallback to name
    std::string mac_address;     // colon-separated, lowercase
    std::string version;         // our project version
    std::string esphome_version; // pinned to api.proto's contract

    // API loop only. Store aggregate levels, never PCM or transcripts.
    struct VoiceDiagnostics {
        std::optional<float> gain;
        std::optional<float> enhanced_peak_pct;
        std::optional<float> raw_peak_pct;
        std::optional<float> first_packet_ms;
        std::optional<float> transcription_ms;
        std::uint64_t checks_accepted = 0;
        std::uint64_t checks_rejected = 0;
        std::uint64_t check_errors = 0;

        void ClearTurn() {
            gain.reset();
            enhanced_peak_pct.reset();
            raw_peak_pct.reset();
            first_packet_ms.reset();
            transcription_ms.reset();
        }
    } voice_diagnostics;

    Preferences preferences;
    std::filesystem::path preferences_path;
    std::filesystem::path wakeword_dir;

    // Microphone input only; never a speaker/playback mute.
    std::atomic<bool>   mic_muted{false};
    std::atomic<double> volume{1.0};

    std::int64_t continue_conversation_delay_ns = 500'000'000LL;
    audio::HaAudioGainConfig ha_audio_gain;
    audio::WakeCutoffs wake_cutoffs;
    int wake_pre_roll_ms = app::kDefaultWakePreRollMs;
    // Explicitly selected backend policy, including while a local model is loading.
    std::string default_voice_backend = "ha";
    const std::string& RequestedVoiceBackend() const noexcept {
        return preferences.voice_backend ? *preferences.voice_backend : default_voice_backend;
    }
    bool AllowsHaQuestionAudio() const noexcept {
        return RequestedVoiceBackend() == "ha";
    }

    // Runtime side effects are supplied by the application, never discovered
    // through concrete service pointers. Invoked on the main loop only.
    struct PreferenceEffects {
        std::function<void(double)> volume_changed;
        std::function<void(bool)> muted_changed;
        std::function<void(bool)> mute_sound;
        std::function<void(int, double)> wake_sensitivity_changed;
        std::function<void(double)> stop_sensitivity_changed;
        std::function<void(int)> mic_noise_changed;
    };
    void SetPreferenceEffects(PreferenceEffects effects) { effects_ = std::move(effects); }

    using VoiceMessageHandler = std::function<bool(
        std::uint32_t, const ::google::protobuf::MessageLite&)>;
    VoiceMessageHandler handle_voice_message;

    using BroadcastFn = std::function<bool(
        std::uint32_t msg_type_id,
        const ::google::protobuf::MessageLite& msg)>;
    BroadcastFn broadcast;

    using ConnectionPredicate = std::function<bool()>;
    // A foreground playback may outlive a subscription. Snapshot this receipt
    // function when the playback starts so it can only answer its requester.
    std::function<bool(bool success, bool question)> announcement_receipt;
    std::optional<std::chrono::steady_clock::time_point> voice_release_deadline;
    int voice_owner_fd = -1;  // Owned by the API loop until unsubscribe or disconnect.
    ConnectionPredicate has_voice_client;
    ConnectionPredicate wants_wake_word_audio;
    std::uint64_t voice_subscription_revision = 0;  // main API loop

    using ConnectionEventFn = std::function<void()>;
    ConnectionEventFn on_client_authenticated;

    ConnectionEventFn on_client_disconnected;
    ConnectionEventFn on_voice_unsubscribed;

    std::vector<std::unique_ptr<entities::Entity>> entities;

    bool StartPreferencesWriter() {
        return preferences_writer_.Start(preferences_path, preferences);
    }

    // True acknowledges queuing, not durable persistence. The worker reports
    // write failures and retries; StopPreferencesWriter flushes on exit.
    bool SavePreferences() {
        return preferences_writer_.Queue(preferences, false);
    }
    bool SaveStartupDefaults() {
        return preferences_writer_.Queue(preferences, true);
    }
    bool RequestPreferencesRecovery() {
        return preferences_writer_.Recover(preferences);
    }
    std::uint64_t PreferencesRevision() const {
        return preferences_writer_.Revision();
    }
    bool CanApplyExternalPreference(const std::string& key, std::uint64_t revision) const {
        return preferences_writer_.CanApplyExternal(key, revision);
    }
    bool StopPreferencesWriter() {
        return preferences_writer_.Stop();
    }

    void PersistVolume(double new_volume);
    double OutputVolume() const {
        return preferences.media_muted ? 0.0 : volume.load(std::memory_order_relaxed);
    }
    void PersistMediaMuted(bool muted);

    void PersistMuted(bool new_muted);

    void PlayMuteToggleSound(bool muted);

    void PersistThinkingSound(bool enabled);

    void PersistContinueConversationDelay(double seconds);

    // n is 1-based.
    void PersistWakeWordSensitivity(int n, double value);
    void PersistStopWordSensitivity(double value);

    // Each clamps to its valid range.
    void PersistMicNoiseSuppression(int value);

    // "ha" or "local".
    void PersistVoiceBackend(const std::string& backend);

    // Shows a notification in HA (persistent_notification.create). The id
    // replaces an earlier notification with the same id. If HA is offline,
    // the latest undelivered notification is replayed after authentication.
    void NotifyHa(const std::string& id, const std::string& title,
                  const std::string& message);

    void FlushPendingNotifications();

    // Words per minute for the local TTS.
    void PersistTtsRate(int rate_wpm);

   private:
    PreferenceEffects effects_;
    PreferencesWriter preferences_writer_;
    struct PendingNotification {
        std::string title;
        std::string message;
    };

    std::map<std::string, PendingNotification> pending_notifications_;
};

}  // namespace lva::state
