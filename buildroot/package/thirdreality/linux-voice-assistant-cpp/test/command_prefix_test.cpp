#include "app/CliOptions.h"
#include "audio/HaAudioGain.h"
#include "audio/IAudioPlayer.h"
#include "audio/ISpeechToText.h"
#include "audio/PcmRingBuffer.h"
#include "audio/WakePrefix.h"
#include "audio/WakeWordEngine.h"
#include "protocol/proto_ids.h"
#include "satellite/LocalStt.h"
#include "satellite/Satellite.h"
#include "state/ServerState.h"
#include "api.pb.h"
#include <array>
#include <chrono>
#include <cstring>
#include <cstdint>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

using namespace lva;

static void Require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

class Player final : public audio::IAudioPlayer {
public:
    DoneCallback pending;
    bool Play(const std::string&, DoneCallback callback) override { pending = std::move(callback); return true; }
    void Stop() override { pending = {}; }
    void Pause() override {}
    void Resume() override {}
    void SetGain(double) override {}
    audio::PlayerState State() const override { return audio::PlayerState::kIdle; }
    void SetStateChangedCallback(StateChangedCallback) override {}
};

static void CheckHaPrefix(bool verify, bool play_music,
                          std::optional<int> override_ms = std::nullopt, bool sound = true, int gap_ms = -1, bool restart = false) {
    state::ServerState state;
    state.preferences.wake_sound = sound;
    Require(state.wake_pre_roll_ms == app::CliOptions{}.wake_pre_roll_ms, "inconsistent pre-roll defaults");
    if (override_ms) state.wake_pre_roll_ms = *override_ms;
    audio::PcmRingBuffer mic(64000, audio::PcmRingBuffer::Channels::kStereo), wake(16000);
    audio::WakeWordEngine engine(wake);
    Player announce, music;
    satellite::Satellite sat(state, mic, engine, &announce, music, {}, [=] { return play_music; });
    audio::WakePrefix local_wake;
    sat.SetWakePrefix(&local_wake);
    std::vector<std::int16_t> pcm;
    for (int i = 0; i < 32000; ++i) {
        pcm.push_back(static_cast<std::int16_t>(i+1));
        pcm.push_back(static_cast<std::int16_t>(-i-1));
    }
    const std::size_t marker = 31000;
    if (gap_ms >= 0) {
        for (int i = 0; i < 400 * 16; ++i) {
            const int ms = i / 16;
            int level = ms < 180 ? 1200 : (ms < 400 - gap_ms ? 300 : 20);
            if (restart && ms >= 180 && ms < 240) level = 20;
            pcm[2 * (marker - 400 * 16 + i)] = i % 2 ? level : -level;
        }
    }
    mic.Write(pcm.data(), pcm.size());
    state.has_voice_client = [] { return true; };
    state.wants_wake_word_audio = [=] { return verify; };
    std::string speech, raw;
    unsigned prefix = 0;
    state.broadcast = [&](auto id, const auto& msg) {
        if (id == proto::kIdVoiceAssistantRequest) {
            const auto& req = static_cast<const ::VoiceAssistantRequest&>(msg);
            Require(req.audio_settings().volume_multiplier() == 1.f, "stream gain");
            prefix = req.wake_word_audio_bytes();
            Require(prefix == req.wake_word_audio_bytes2(), "unaligned verification prefix");
        } else if (id == proto::kIdVoiceAssistantAudio) {
            const auto& audio = static_cast<const ::VoiceAssistantAudio&>(msg);
            speech += audio.data(); raw += audio.data2();
        }
        return true;
    };
    if (verify && !play_music) {
        auto reject = [&](std::optional<std::size_t> end) {
            sat.OnWakeDetected("fixture", .45f, end, true);
            sat.OnLoopTick();
            Require(speech.empty() && raw.empty() && !announce.pending && !prefix,
                    "verification-only wake started an ordinary turn");
        };
        reject(std::nullopt);  // Dropped capture.
        reject(0);             // Marker has no prefix left in the ring.
        state.wants_wake_word_audio = [] { return false; };
        reject(marker * 2);
        state.wants_wake_word_audio = [] { return true; };
    }
    if (verify && play_music) {
        sat.OnWakeDetected("fixture", .45f, marker * 2, true);
        sat.OnLoopTick();
        Require(speech.empty() && !announce.pending, "weak wake bypassed during playback");
    }
    sat.OnWakeDetected("fixture", .9f, marker * 2, verify && !play_music);
    sat.OnLoopTick();
    Require(bool(announce.pending) == (sound && !verify), "unexpected HA wake sound");
    Require(!speech.empty(), "missing first packet while chime is pending");
    for (int i=0; i<20; ++i) sat.OnLoopTick();
    // A fast command can start 300 ms before the model reports a wake.
    const bool separated = gap_ms >= 100 && !verify && !play_music && !restart && !override_ms;
    if (!override_ms && !separated) {
        constexpr std::size_t command_start = marker - 300 * 16;
        Require(speech.size() >= (pcm.size() / 2 - command_start) * sizeof(std::int16_t),
                "default pre-roll clipped a command before wake detection");
    }
    const std::size_t history = verify && !play_music ? 24000 :
        (separated ? gap_ms - 40 : state.wake_pre_roll_ms) * 16;
    Require(prefix == (verify && !play_music ? history * 2 : 0), "prefix length");
    std::string expected_speech, expected_raw;
    for (std::size_t f=marker-history; f<pcm.size()/2; ++f) {
        expected_speech.append(reinterpret_cast<const char*>(&pcm[f*2]),2);
        expected_raw.append(reinterpret_cast<const char*>(&pcm[f*2+1]),2);
    }
    Require(speech == expected_speech && raw == expected_raw, "missing or reordered first syllable samples");
    std::array<std::int16_t, audio::WakePrefix::kSamples> head{};
    Require(speech.size() >= sizeof(head), "short test utterance");
    std::memcpy(head.data(), speech.data(), sizeof(head));
    const bool eligible = sound && !verify && !play_music && !override_ms;
    Require(local_wake.Take(head) == (eligible ? history / 160 : 0),
            "Wyoming marker did not match the transmitted speech prefix");
    const auto& metrics = state.voice_diagnostics;
    Require(metrics.raw_peak_pct && metrics.raw_peak_pct == metrics.enhanced_peak_pct &&
            *metrics.raw_peak_pct > 97 && metrics.first_packet_ms, "dual audio diagnostics");
    if (verify && !play_music) {
        ::VoiceAssistantEventResponse event;
        event.set_event_type(::VOICE_ASSISTANT_WAKE_WORD_REJECTED);
        sat.HandleMessage(proto::kIdVoiceAssistantEventResponse, event);
        Require(metrics.checks_rejected == 1 && !metrics.checks_accepted && !metrics.check_errors,
                "wake rejection not counted");
    }
    sat.OnDisconnected();
    Require(!metrics.gain && !metrics.enhanced_peak_pct && !metrics.raw_peak_pct, "stale peaks");
}

class CaptureStt final : public audio::ISpeechToText {
public:
    std::atomic<bool> marker{false};
    bool Start() override { return true; }
    void Stop() override {}
    void AcceptWaveform(const std::int16_t* pcm, std::size_t n) override {
        for (std::size_t i=0; i<n; ++i) if (pcm[i] == 12345) marker.store(true);
    }
    void InputFinished() override {}
    bool IsFinal() const override { return false; }
    std::string Result() const override { return {}; }
    void Reset() override {}
};

static void CheckLocalPrefix(bool chime_ok, bool sound = true) {
    state::ServerState state;
    state.preferences.wake_sound = sound;
    audio::PcmRingBuffer mic(32000), wake(32000), tap(32000);
    audio::WakeWordEngine engine(wake);
    Player announce, music;
    auto listener = std::make_unique<CaptureStt>();
    auto* captured = listener.get();
    satellite::LocalStt stt(std::move(listener), tap, {});
    satellite::Satellite sat(state, mic, engine, &announce, music, {});
    stt.Start();
    for (int i=0; !stt.Ready() && i<200; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    Require(stt.Ready(), "STT not ready");
    satellite::LocalVoiceConfig local;
    local.stt = &stt;
    sat.EnableLocalVoice(local);
    sat.OnWakeDetected("fixture", .9f);
    sat.OnLoopTick();
    Require(bool(announce.pending) == sound, "unexpected local wake sound");
    std::vector<std::int16_t> word(1600, 12345);
    tap.Write(word.data(), word.size());
    if (sound) std::exchange(announce.pending, {})(chime_ok);
    for (int i=0; !captured->marker.load() && i<200; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    Require(captured->marker.load(), "prefix was discarded after chime completion");
}

static void CheckAutoGain() {
    using Ring = audio::PcmRingBuffer;
    Ring ring(6400, Ring::Channels::kStereo);
    audio::HaAudioGainConfig config;
    Require(config.multiplier == 1.f && config.auto_limit == 1.5f, "default HA gain");
    config.multiplier.reset();
    auto check = [&](int level, int raw, bool stationary, float expected, int boost_db = 0) {
        std::vector<std::int16_t> input(6400 * 2);
        for (int i = 0; i < 6400; ++i) {
            if (stationary || i >= 1600) input[2*i] = (i % 2 ? -level : level);
            input[2*i + 1] = raw;
        }
        Require(ring.Write(input.data(), input.size()) == input.size(), "test input");
        Require(audio::HaAudioGain(config, ring, false, boost_db) == expected, "auto gain selection");
        Require(audio::HaAudioGain(config, ring, true, boost_db) == 1, "amplified playback");
        std::vector<std::int16_t> output(input.size());
        Require(ring.Read(output.data(), output.size()) == output.size() && input == output,
                "gain analysis consumed or changed PCM");
    };
    check(0, 0, false, 1);
    check(1000, 50, true, 1);
    check(20, 20, false, 1);
    check(1000, 500, false, 1.5);
    check(1000, -32768, false, 1);
    check(10000, 50, false, 1);
    config.auto_limit = 1.25f;
    check(1000, 500, false, 1.25);
    check(1000, 500, false, 1, 6);
    Require(audio::HaAudioGain(config, ring, false, 0) == 1.f, "empty buffer");
    config.multiplier = 0.75f;
    check(1000, 500, false, 0.75f, 6);
}

int main() {
    CheckAutoGain();
    for (int gap : {0, 80, 100, 160}) CheckHaPrefix(false, false, {}, true, gap);
    CheckHaPrefix(false, false, {}, true, 100, true);
    CheckHaPrefix(true, false, {}, true, 100);
    CheckHaPrefix(false, true, {}, false, 100);
    CheckHaPrefix(false, false, 700);
    CheckHaPrefix(true, false, 700);
    CheckHaPrefix(false, false);
    CheckHaPrefix(true, false);
    CheckHaPrefix(true, true);
    CheckHaPrefix(false, false, 0);
    CheckHaPrefix(false, false, 200);
    CheckHaPrefix(true, false, 0);
    CheckHaPrefix(false, false, std::nullopt, false);
    CheckHaPrefix(true, false, std::nullopt, false);
    CheckLocalPrefix(true, false);
    CheckLocalPrefix(false);
    CheckLocalPrefix(true);
    std::cout << "PASS exact first PCM, paired channels, verification/bypass and late chime failure\n";
}
