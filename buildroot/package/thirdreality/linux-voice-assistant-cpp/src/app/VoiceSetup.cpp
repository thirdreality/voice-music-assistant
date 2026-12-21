#include <utility>

#include "app/Application.h"
#include "audio/AudioCapture.h"
#include "audio/LibMpvPlayer.h"
#include "audio/MicroWakeWord.h"
#include "audio/PcmRingBuffer.h"
#include "audio/SpeechEngineManager.h"
#include "audio/WakeWordEngine.h"
#include "entities/MediaPlayerEntity.h"
#include "satellite/LocalStt.h"
#include "satellite/LocalTts.h"
#include "satellite/Satellite.h"
#include "sendspin/SendspinHub.h"
#include "tr/ModelDownloader.h"
#include "tr/SoundConfWatcher.h"
#include "tr/Supervisor.h"
#include "tr/SupervisorHttpServer.h"
#include "util/Log.h"

namespace lva::app {
namespace {
constexpr const char* kTag = "main";
}

void Application::StartVoice() {
    state.ha_audio_gain = cli.ha_audio_gain;
    state.wake_cutoffs = cli.wake_cutoffs;
    state.wake_pre_roll_ms = cli.wake_pre_roll_ms;
    satellite = std::make_unique<lva::satellite::Satellite>(
        state, *satellite_ring, *wakeword_engine, announce_player.get(), *music_player,
        [this](double level) {
            if (sendspin_hub) sendspin_hub->SetDuckingLevel(level);
        },
        [this] { return sendspin_active && sendspin_hub->IsActive(); });
    media_player_entity->SetVoiceActions({
        .owns_announcement = [this] { return satellite->OwnsAnnouncePlayback(); },
        .prepare_announcement = [this] { satellite->PrepareForMediaAnnouncement(); },
        .foreground_playing = [this](bool active) {
            satellite->SetForegroundPlaying(active);
            UpdateCapturePlayback();
        },
    });
    state.handle_voice_message = [this](std::uint32_t id,
                                        const ::google::protobuf::MessageLite& message) {
        return satellite->HandleMessage(id, message);
    };

    if (use_local_voice) {
        PrepareEngines();

        lva::satellite::LocalStt::Options stt_opts;
        stt_opts.dump_wav_path = cli.stt_dump_wav;
        stt_opts.dump_directory = cli.stt_dump_dir;
        local_stt = std::make_unique<lva::satellite::LocalStt>(
            engines->NewLocalStt(), *local_stt_ring, stt_opts);
        local_stt->Start();

        local_tts = std::make_unique<lva::satellite::LocalTts>(
            *engines, TtsSpeed(state.preferences.tts_rate.value_or(kDefaultTtsRate)));
        if (!local_tts->Start()) {
            LVA_LOGW(kTag, "local TTS unavailable; replies will be silent");
            local_tts.reset();
        }

        lva::satellite::LocalVoiceConfig voice_cfg;
        voice_cfg.stt = local_stt.get();
        voice_cfg.tts = local_tts.get();
        voice_cfg.conversation_agent = cli.conversation_agent;
        satellite->EnableLocalVoice(std::move(voice_cfg));
    }
    UpdateSharing();
    LVA_LOGI(kTag, "voice backend=%s", use_local_voice ? "local" :
             (state.RequestedVoiceBackend() == "ha" ? "ha" : "waiting for local STT"));

    satellite->SetShadowWakeEngine(audio_capture->SupportsLinearWake() ? linear_wakeword_engine.get() : nullptr);


    state.on_voice_unsubscribed = [this] { satellite->OnVoiceUnsubscribed(); };
    state.on_client_disconnected = [this] { satellite->OnDisconnected(); };

    sound_watcher = std::make_unique<lva::tr::SoundConfWatcher>(state, cli.preferences_file);

    supervisor_http = std::make_unique<lva::tr::SupervisorHttpServer>(*supervisor);
    if (!supervisor_http->Start()) {
        LVA_LOGW(kTag,
                 "supervisor HTTP failed to start; OTA over "
                 "the legacy supervisor API will not be "
                 "available (HA UI Update entity still works)");
    }
}

}  // namespace lva::app
