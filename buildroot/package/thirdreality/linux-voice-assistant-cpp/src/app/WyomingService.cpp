#include "app/Application.h"

#include "audio/SpeechEngineManager.h"
#include "satellite/Satellite.h"
#include "tr/ModelDownloader.h"
#include "util/Log.h"

namespace lva::app {
void Application::PrepareEngines() {
    if (engines) return;
    audio::WhisperStt::Config stt;
    stt.model_path = cli.stt_model;
    stt.num_threads = cli.stt_threads;
    audio::SanoTts::Config tts;
    tts.espeak_data_dir = cli.tts_data_dir;
    tts.voice_dir = kTtsVoiceDir;
    tts.threads = cli.tts_threads;
    engines = std::make_unique<audio::SpeechEngineManager>(
        std::move(stt), std::move(tts), use_local_voice, cli.wyoming.idle_seconds);
}

void Application::UpdateSharing() {
    const auto& options = cli.wyoming;
    if (!options.stt && !options.tts) return;
    const auto now = std::chrono::steady_clock::now();
    if (now < next_sharing_update) return;
    next_sharing_update = now + std::chrono::milliseconds(500);
    if (options.tts && !wyoming_server) {
        const std::filesystem::path voice(kTtsVoiceDir);
        std::error_code ec;
        state.sharing_tts = std::filesystem::is_regular_file(voice / "front_f32.bin", ec) &&
            std::filesystem::is_regular_file(voice / "dec_q8.bin", ec) &&
            std::filesystem::is_regular_file(std::filesystem::path(cli.tts_data_dir) / "phontab", ec);
        if (!state.sharing_tts) LVA_LOGW("wyoming", "Amy voice or phonemizer data missing");
    }
    const bool stt_ready = options.stt && SttModelReady();
    if (!options.stt || stt_ready || !state.network_policy.Allowed()) {
        sharing_notice_sent = false;
    } else if (!sharing_notice_sent && state.has_voice_client && state.has_voice_client()) {
        std::string notice;
        if (!stt_model_downloader)
            notice = "Check the configured Whisper model path.";
        else if (stt_model_downloader->GetStatus().phase == tr::ModelDownloader::Phase::kFailed)
            notice = "Whisper download failed. Check the network and available storage.";
        if (!notice.empty()) {
            state.NotifyHa("lva_wyoming_stt", "Shared speech recognition", state.name + ": " + notice);
            sharing_notice_sent = true;
        }
    }
    if (!wyoming_server) {
        PrepareEngines();
        if (satellite && options.stt) satellite->SetWakePrefix(&engines->wake_prefix);
        const auto suffix = state.mac_address.size() >= 5 ?
            state.mac_address.substr(state.mac_address.size() - 5) : state.name;
        auto label = std::string("3R Speaker ") + suffix;
        std::erase(label, ':');
        wyoming_server = std::make_unique<wyoming::Server>(cli.wyoming, label, *engines);
    }
    wyoming_server->Update(stt_ready, state.sharing_tts,
        TtsSpeed(state.preferences.tts_rate.value_or(kDefaultTtsRate)), state.voice_owner_fd);
}
}  // namespace lva::app
