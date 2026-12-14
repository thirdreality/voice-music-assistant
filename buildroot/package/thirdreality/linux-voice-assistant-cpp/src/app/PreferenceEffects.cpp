#include "app/Application.h"
#include "audio/AudioCapture.h"
#include "audio/LibMpvPlayer.h"
#include "audio/WakeWordEngine.h"
#include "audio/WebRtcProcessor.h"
#include "entities/MediaPlayerEntity.h"
#include "entities/MuteSwitchEntity.h"
#include "satellite/Satellite.h"
#include "sendspin/SendspinHub.h"
#include "tr/LedRing.h"
#include "tr/MicMuteGpio.h"
#include "tr/SystemVolume.h"
#include "util/Log.h"

namespace lva::app {

void Application::BindPreferenceEffects() {
    state.SetPreferenceEffects({
        .volume_changed =
            [this](double volume) {
                const int percent = static_cast<int>(volume * 100.0 + 0.5);
                lva::tr::SetSystemVolume(percent);
                lva::tr::ShowVolumeChanged();
                if (sendspin_active) {
                    const auto requested = state.volume.load(std::memory_order_relaxed);
                    sendspin_hub->SetVolume(static_cast<int>(requested * 100.0 + 0.5));
                }
                if (media_player_entity) media_player_entity->BroadcastState();
            },
        .muted_changed =
            [this](bool muted) {
                if (audio_capture) audio_capture->SetMicMuted(muted);
                if (wakeword_engine) wakeword_engine->DiscardCaptureHistory();
                if (linear_wakeword_engine) linear_wakeword_engine->DiscardCaptureHistory();
                if (mic_mute_gpio) mic_mute_gpio->SyncToHardware(muted);
                if (muted && satellite) satellite->OnMicMuted();
                if (mute_switch_entity) mute_switch_entity->BroadcastState();
                if (media_player_entity) media_player_entity->BroadcastState();
            },
        .mute_sound =
            [this](bool muted) {
                if (announce_player) {
                    // Mic feedback must never replace speaker playback. Keep
                    // pending synthesis, paused media and timer alarms intact.
                    if ((satellite && !satellite->IsIdle()) ||
                        announce_player->State() != lva::audio::PlayerState::kIdle ||
                        (music_player && music_player->State() != lva::audio::PlayerState::kIdle) ||
                        (sendspin_active && sendspin_hub->IsGroupPlaying())) return;
                    announce_player->Play(
                        muted ? "/usr/share/thirdreality/sounds/mute_switch_on.flac"
                              : "/usr/share/thirdreality/sounds/mute_switch_off.flac",
                        {});
                }
            },
        .wake_sensitivity_changed = [this](int, double) {
            if (satellite) satellite->RefreshWakeCutoffs();
        },
        .stop_sensitivity_changed = [this](double) {
            if (satellite) satellite->RefreshWakeCutoffs();
        },
        .mic_noise_changed =
            [this](int noise) {
                if (webrtc_processor) webrtc_processor->SetNoiseLevel(noise);
                if (audio_capture) audio_capture->SetAfeNoiseLevel(noise);
            },
    });
}

}  // namespace lva::app
