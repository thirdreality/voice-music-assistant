#include <algorithm>
#include <utility>
#include <vector>

#include "app/Application.h"
#include "audio/AudioCapture.h"
#include "audio/LibMpvPlayer.h"
#include "audio/WakeSelection.h"
#include "audio/WebRtcProcessor.h"
#include "entities/DiagnosticSensor.h"
#include "entities/EventEntity.h"
#include "entities/MediaPlayerEntity.h"
#include "entities/MuteSwitchEntity.h"
#include "entities/NetworkSwitchEntity.h"
#include "entities/NumberEntity.h"
#include "entities/SelectEntity.h"
#include "entities/SendspinSwitchEntity.h"
#include "entities/ThinkingSoundEntity.h"
#include "entities/UpdateEntity.h"
#include "satellite/LocalTts.h"
#include "satellite/Satellite.h"
#include "sendspin/SendspinHub.h"
#include "tr/ModelDownloader.h"
#include "tr/Supervisor.h"
#include "util/Log.h"

namespace lva::app {
namespace {
constexpr const char* kTag = "main";

// Publish observers only after the owning container has accepted the entity.
// A failed vector allocation destroys the temporary without leaving a dangling
// observer for Application::Shutdown().
template <class T>
T* RegisterEntity(lva::state::ServerState& state, std::unique_ptr<T> entity) {
    auto* observer = entity.get();
    state.entities.push_back(std::move(entity));
    return observer;
}

}  // namespace

std::string Application::DownloadNotice() const {
    const std::string name = state.name;
    if (!stt_model_downloader) {
        return name +
               ": the local speech model is missing; check the configured model path.";
    }
    const auto st = stt_model_downloader->GetStatus();
    return name + ": the speech model is still downloading (" + std::to_string(st.percent) +
           "%). Local wake input becomes available when the download finishes.";
}

void Application::RegisterEntities() {
    std::uint32_t next_key = 0;

    {
        auto media = std::make_unique<lva::entities::MediaPlayerEntity>(
            next_key++, state, music_player.get(), announce_player.get(), webrtc_processor.get());
        media_player_entity = RegisterEntity(state, std::move(media));
    }

    SetupSendspin();

    {
        auto mute = std::make_unique<lva::entities::MuteSwitchEntity>(next_key++, state);
        mute_switch_entity = RegisterEntity(state, std::move(mute));
    }
    state.entities.push_back(
        std::make_unique<lva::entities::ThinkingSoundEntity>(next_key++, state));

    state.entities.push_back(std::make_unique<lva::entities::NumberEntity>(
        next_key++, lva::entities::NumberEntity::Config{
                        .object_id = "wake_word_1_sensitivity",
                        .display_name = "Wake Word 1 Sensitivity",
                        .icon = "",
                        .min_value = 0.0,
                        .max_value = 1.0,
                        .step = 0.001,
                        .mode_enum = 1,  // BOX
                        .disabled_by_default = true,
                        .getter =
                            [this] {
                                const double fallback = use_openwakeword
                                                            ? kDefaultOpenWakeSensitivity
                                                            : kDefaultMicroWakeSensitivity;
                                return state.preferences.wake_word_1_sensitivity.value_or(fallback);
                            },
                        .setter = [this](double v) { state.PersistWakeWordSensitivity(1, v); },
                    }));

    state.entities.push_back(std::make_unique<lva::entities::NumberEntity>(
        next_key++, lva::entities::NumberEntity::Config{
                        .object_id = "wake_word_2_sensitivity",
                        .display_name = "Wake Word 2 Sensitivity",
                        .icon = "",
                        .min_value = 0.0,
                        .max_value = 1.0,
                        .step = 0.001,
                        .mode_enum = 1,
                        .disabled_by_default = true,
                        .getter =
                            [this] {
                                const double fallback = use_openwakeword
                                                            ? kDefaultOpenWakeSensitivity
                                                            : kDefaultMicroWakeSensitivity;
                                return state.preferences.wake_word_2_sensitivity.value_or(fallback);
                            },
                        .setter = [this](double v) { state.PersistWakeWordSensitivity(2, v); },
                    }));

    state.entities.push_back(std::make_unique<lva::entities::NumberEntity>(
        next_key++, lva::entities::NumberEntity::Config{
                        .object_id = "stop_word_sensitivity",
                        .display_name = "Stop Word Sensitivity",
                        .icon = "mdi:hand-back-left",
                        .min_value = 0.0,
                        .max_value = 1.0,
                        .step = 0.001,
                        .mode_enum = 1,
                        .disabled_by_default = true,
                        .getter =
                            [this] {
                                return state.preferences.stop_word_sensitivity.value_or(
                                    kDefaultStopSensitivity);
                            },
                        .setter = [this](double v) { state.PersistStopWordSensitivity(v); },
                    }));

    state.entities.push_back(std::make_unique<lva::entities::NumberEntity>(
        next_key++, lva::entities::NumberEntity::Config{
                        .object_id = "continue_conversation_delay",
                        .display_name = "Continue Conversation Delay",
                        .icon = "mdi:timer-sand",
                        .min_value = 0.0,
                        .max_value = 10.0,
                        .step = 0.1,
                        .mode_enum = 1,  // BOX
                        .disabled_by_default = true,
                        .getter =
                            [this, default_ccd = cli.continue_conversation_delay] {
                                return state.preferences.continue_conversation_delay.value_or(
                                    default_ccd);
                            },
                        .setter = [this](double v) { state.PersistContinueConversationDelay(v); },
                    }));

    ++next_key;  // Retired mic_gain key. Preserve keys for existing HA entities.

    {
        static const std::vector<std::string> kNoiseOptions = {
            "Off", "Low", "Medium", "High", "Max",
        };
        state.entities.push_back(std::make_unique<lva::entities::SelectEntity>(
            next_key++, lva::entities::SelectEntity::Config{
                            .object_id = "mic_noise",
                            .display_name = "Mic Noise Suppression",
                            .icon = "mdi:waveform",
                            .options = kNoiseOptions,
                            .disabled_by_default = true,
                            .getter = [this]() -> std::string {
                                const int idx =
                                    std::clamp(state.preferences.mic_noise_suppression, 0, 4);
                                return kNoiseOptions[static_cast<std::size_t>(idx)];
                            },
                            .setter =
                                [this](const std::string& label) {
                                    for (std::size_t i = 0; i < kNoiseOptions.size(); ++i) {
                                        if (kNoiseOptions[i] == label) {
                                            state.PersistMicNoiseSuppression(static_cast<int>(i));
                                            return;
                                        }
                                    }
                                    LVA_LOGW(kTag, "mic_noise: unknown label '%s'", label.c_str());
                                },
                        }));
    }

    ++next_key;  // Retired mic_volume key.

    // Created later if the local backend is in use; the rate entity below
    // applies changes to it.

    // Set when HA picks another voice backend; main loop restarts LVA.
    const auto backend_label = [this]() -> std::string {
        const auto backend = state.preferences.voice_backend.value_or(cli.voice_backend);
        return backend == "local" ? kVoiceBackendLocal : kVoiceBackendHa;
    };
    auto backend_select = std::make_unique<lva::entities::SelectEntity>(
        next_key++,
        lva::entities::SelectEntity::Config{
            .object_id = "speech_processing",
            .display_name = "Speech Processing",
            .icon = "mdi:account-voice",
            .options = {kVoiceBackendHa, kVoiceBackendLocal},
            .getter = backend_label,
            .setter =
                [this](const std::string& label) {
                    std::string backend;
                    if (label == kVoiceBackendHa)
                        backend = "ha";
                    else if (label == kVoiceBackendLocal)
                        backend = "local";
                    else {
                        LVA_LOGW(kTag, "speech_processing: unknown label '%s'", label.c_str());
                        return;
                    }
                    const bool policy_changed = state.RequestedVoiceBackend() != backend;
                    state.PersistVoiceBackend(backend);
                    reported_stt_unavailable = false;
                    const bool want_local = IsLocalBackend(backend);
                    if (want_local && !SttModelReady()) {
                        // Keep the selected routing policy while the model is installed.
                        if (stt_model_downloader)
                            stt_model_downloader->Start(lva::tr::RequestSource::Explicit);
                        state.NotifyHa(kVoiceNotifyId, kVoiceNotifyTitle, DownloadNotice());
                        return;
                    }
                    // Picking the running backend again cancels a pending
                    // switch, e.g. back to HA right after the model finished.
                    restart_for_backend = (want_local != use_local_voice) || policy_changed;
                    if (restart_for_backend) {
                        LVA_LOGI(kTag, "voice backend -> %s; restart pending", backend.c_str());
                    }
                },
        });
    backend_select_ptr = RegisterEntity(state, std::move(backend_select));

    state.entities.push_back(std::make_unique<lva::entities::NumberEntity>(
        next_key++, lva::entities::NumberEntity::Config{
                        .object_id = "speech_rate",
                        .display_name = "Speech Rate (Local TTS)",
                        .icon = "mdi:speedometer",
                        .min_value = 100.0,
                        .max_value = 250.0,
                        .step = 5.0,
                        .mode_enum = 2,  // SLIDER
                        .disabled_by_default = true,
                        .getter =
                            [this] {
                                return static_cast<double>(
                                    state.preferences.tts_rate.value_or(kDefaultTtsRate));
                            },
                        .setter =
                            [this](double v) {
                                const int rate = static_cast<int>(v);
                                state.PersistTtsRate(rate);
                                if (local_tts) local_tts->SetSpeed(TtsSpeed(rate));
                            },
                    }));

    state.entities.push_back(std::make_unique<lva::entities::SendspinSwitchEntity>(
        next_key++, [this] { return state.preferences.sendspin_enabled; },
        [this](bool on) {
            state.PersistSendspinEnabled(on);
            if (on == sendspin_hub->IsStarted()) return;
            if (on && !SetSendspinRunning(true)) {
                LVA_LOGW(kTag, "Sendspin start failed; retrying");
            } else if (!on) {
                SetSendspinRunning(false);
            }
        }));

    const std::uint32_t home_button_entity_key = next_key++;
    {
        auto ev = std::make_unique<lva::entities::EventEntity>(
            home_button_entity_key,
            lva::entities::EventEntity::Config{
                .object_id = "thirdreality_home_button",
                .display_name = "Home Button",
                .icon = "mdi:gesture-tap-button",
                .event_types = {"single_press", "double_press", "triple_press"},
            });
        home_button_entity = RegisterEntity(state, std::move(ev));
    }

    supervisor = std::make_unique<lva::tr::Supervisor>(state.network_policy);
    {
        auto upd = std::make_unique<lva::entities::UpdateEntity>(next_key++, state, *supervisor);
        update_entity_ptr = RegisterEntity(state, std::move(upd));
    }

    auto network_switch = std::make_unique<lva::entities::NetworkSwitchEntity>(next_key++, state);
    network_switch_ptr = RegisterEntity(state, std::move(network_switch));

    state.entities.push_back(std::make_unique<lva::entities::NumberEntity>(
        next_key++, lva::entities::NumberEntity::Config{
                        .object_id = "speech_boost_db",
                        .display_name = "STT Speech Boost (dB)",
                        .icon = "mdi:microphone-plus",
                        .min_value = 0.0,
                        .max_value = 12.0,
                        .step = 1.0,
                        .mode_enum = 1,
                        .disabled_by_default = true,
                        .getter = [this] { return state.preferences.speech_boost_db; },
                        .setter = [this](double v) {
                            const int db = static_cast<int>(v + 0.5);
                            if (state.preferences.speech_boost_db == db) return;
                            state.preferences.speech_boost_db = db;
                            if (audio_capture) audio_capture->SetSpeechBoostDb(db);
                            if (!state.SavePreferences()) LVA_LOGW(kTag, "cannot save STT boost");
                        },
                    }));

    // Zero means automatic. An actual zero threshold would trigger on noise.
    for (const auto& cutoff : lva::state::kWakeCutoffs) {
        const auto field = cutoff.field;
        state.entities.push_back(std::make_unique<lva::entities::NumberEntity>(
            next_key++, lva::entities::NumberEntity::Config{
                .object_id = cutoff.key,
                .display_name = cutoff.name,
                .icon = "mdi:tune",
                .min_value = 0.0,
                .max_value = 1.0,
                .step = 0.001,
                .mode_enum = 1,
                .disabled_by_default = true,
                .getter = [this, field] { return (state.preferences.*field).value_or(0.0); },
                .setter = [this, field](double value) {
                    auto& setting = state.preferences.*field;
                    if (value == setting.value_or(0.0)) return;
                    setting = value > 0 ? std::optional<double>(value) : std::nullopt;
                    if (satellite) satellite->RefreshWakeCutoffs();
                    if (!state.SavePreferences()) LVA_LOGW(kTag, "cannot save wake cutoff");
                },
            }));
    }

    // The retired mic_gain Number accepted 0..31. Never reinterpret those
    // values or its stored mic_auto_gain as a server-side amplitude factor.
    using lva::entities::NumberEntity;
    using lva::entities::SelectEntity;
    state.entities.push_back(std::make_unique<SelectEntity>(
        next_key++, SelectEntity::Config{
            .object_id = "ha_audio_gain_mode",
            .display_name = "Mic Auto Gain",
            .icon = "mdi:microphone-plus",
            .options = {"Standard", "Manual", "Auto"},
            .disabled_by_default = true,
            .getter = [this] { return state.preferences.ha_audio_gain_mode; },
            .setter = [this](const std::string& mode) {
                if (mode != "Standard" && mode != "Manual" && mode != "Auto") return;
                if (state.preferences.ha_audio_gain_mode == mode) return;
                state.preferences.ha_audio_gain_mode = mode;
                if (!state.SavePreferences()) LVA_LOGW(kTag, "cannot save HA gain mode");
            },
        }));
    auto add_gain = [this, &next_key](const char* id, const char* name, double minimum,
                                      double lva::state::Preferences::*field) {
        state.entities.push_back(std::make_unique<NumberEntity>(
            next_key++, NumberEntity::Config{
                .object_id = id,
                .display_name = name,
                .icon = "mdi:tune",
                .min_value = minimum,
                .max_value = 2.0,
                .step = 0.05,
                .disabled_by_default = true,
                .getter = [this, field] { return state.preferences.*field; },
                .setter = [this, field](double value) {
                    if (state.preferences.*field == value) return;
                    state.preferences.*field = value;
                    if (!state.SavePreferences()) LVA_LOGW(kTag, "cannot save HA audio multiplier");
                },
            }));
    };
    add_gain("ha_audio_multiplier", "HA Audio Multiplier", 0.5, &lva::state::Preferences::ha_audio_multiplier);
    add_gain("ha_auto_gain_limit", "HA Auto Gain Limit", 1.0, &lva::state::Preferences::ha_auto_gain_limit);

    state.entities.push_back(std::make_unique<NumberEntity>(
        next_key++, NumberEntity::Config{
            .object_id = "ha_command_pre_roll_ms",
            .display_name = "HA Command Pre-roll (ms)",
            .icon = "mdi:timer-outline",
            .min_value = 0,
            .max_value = 2000,
            .step = 10,
            .disabled_by_default = true,
            .getter = [this] { return state.preferences.ha_command_pre_roll_ms.value_or(state.wake_pre_roll_ms); },
            .setter = [this](double value) {
                state.preferences.ha_command_pre_roll_ms = static_cast<int>(value + 0.5);
                if (!state.SavePreferences()) LVA_LOGW(kTag, "cannot save HA command pre-roll");
            },
        }));

    using lva::entities::DiagnosticSensor;
    auto add_sensor = [this, &next_key](const char* id, const char* name, const char* unit,
                                        int decimals, DiagnosticSensor::Getter getter) {
        diagnostics.push_back(RegisterEntity(state, std::make_unique<DiagnosticSensor>(
            next_key++, id, name, unit, decimals, std::move(getter))));
    };
    add_sensor("ha_applied_gain", "HA Applied Gain", "", 2,
               [this] { return state.voice_diagnostics.gain; });
    add_sensor("ha_enhanced_peak", "HA Enhanced Audio Peak", "%", 2,
               [this] { return state.voice_diagnostics.enhanced_peak_pct; });
    add_sensor("ha_raw_peak", "HA Raw Audio Peak", "%", 2,
               [this] { return state.voice_diagnostics.raw_peak_pct; });
    add_sensor("ha_first_packet_ms", "Wake to First Audio", "ms", 0,
               [this] { return state.voice_diagnostics.first_packet_ms; });
    add_sensor("ha_transcription_ms", "End of Speech to Transcript", "ms", 0,
               [this] { return state.voice_diagnostics.transcription_ms; });
    add_sensor("ha_wake_accepted", "HA Wake Checks Accepted", "", 0,
               [this] { return state.voice_diagnostics.checks_accepted; });
    add_sensor("ha_wake_rejected", "HA Wake Checks Rejected", "", 0,
               [this] { return state.voice_diagnostics.checks_rejected; });
    add_sensor("ha_wake_errors", "HA Wake Check Errors", "", 0,
               [this] { return state.voice_diagnostics.check_errors; });
    add_sensor("mic_dropped_frames", "Mic Upload Ring Dropped Frames", "", 0,
               [this]() -> std::optional<float> {
                   if (!audio_capture) return std::nullopt;
                   return audio_capture->DroppedFrames();
               });

    add_sensor("sendspin_disconnects", "Sendspin Disconnects", "", 0,
               [this]() -> std::optional<float> {
                   if (!sendspin_hub) return std::nullopt;
                   return sendspin_hub->Disconnects();
               });
    add_sensor("sendspin_output_stalls", "Sendspin Output Stalls", "", 0,
               [this]() -> std::optional<float> {
                   if (!sendspin_hub) return std::nullopt;
                   return sendspin_hub->OutputStalls();
               });

    // Append new controls so previously published entity keys remain stable.
    using Sound = lva::entities::ThinkingSoundEntity;
    state.entities.push_back(std::make_unique<Sound>(next_key++, state, Sound::Cue::Wake));
    state.entities.push_back(std::make_unique<SelectEntity>(
        next_key++, SelectEntity::Config{
            .object_id = "wake_word_sensitivity",
            .display_name = "Wake Word Sensitivity",
            .icon = "mdi:ear-hearing",
            .options = state.preferences.kWakeProfiles,
            .getter = [this] { return state.preferences.wake_sensitivity_profile; },
            .setter = [this](const std::string& profile) {
                auto& prefs = state.preferences;
                if (!prefs.SelectWakeProfile(profile)) return;
                if (wakeword_engine) audio::ResolveWakeSensitivities(*wakeword_engine, prefs);
                if (satellite) satellite->RefreshWakeCutoffs();
                if (!state.SavePreferences()) LVA_LOGW(kTag, "cannot save wake sensitivity");
                if (!state.broadcast) return;
                for (const auto& entity : state.entities) {
                    const auto& id = entity->object_id();
                    if (id == "wake_word_1_sensitivity" || id == "wake_word_2_sensitivity")
                        entity->OnSubscribeStates(state.broadcast);
                }
            },
        }));

    LVA_LOGI(kTag, "registered %zu entities", state.entities.size());

    if (update_entity_ptr != nullptr) {
        state.on_client_authenticated = [this] { update_entity_ptr->TriggerCheck(); };
    }
}

}  // namespace lva::app
