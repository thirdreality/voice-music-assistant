#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <thread>
#include <vector>

#include "api.pb.h"
#include "audio/IAudioPlayer.h"
#include "audio/ISpeechToText.h"
#include "audio/PcmRingBuffer.h"
#include "audio/WakeWordEngine.h"
#include "audio/WhisperStt.h"
#include "protocol/MessageRegistry.h"
#include "satellite/LocalStt.h"
#include "audio/SpeechEngineManager.h"
#include "satellite/LocalTts.h"
#include "satellite/Satellite.h"
#include "state/ServerState.h"

using namespace lva;

namespace {
void Check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

template <typename Pred>
void WaitUntil(Pred predicate, const char* message) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!predicate()) {
        Check(std::chrono::steady_clock::now() < until, message);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

class Player final : public audio::IAudioPlayer {
public:
    bool Play(const std::string& media, DoneCallback done) override {
        current = media;
        completion = std::move(done);
        return true;
    }
    void Stop() override { current.clear(); completion = {}; }
    void Pause() override {}
    void Resume() override {}
    void SetGain(double) override {}
    void SetStateChangedCallback(StateChangedCallback) override {}
    audio::PlayerState State() const override {
        return current.empty() ? audio::PlayerState::kIdle : audio::PlayerState::kPlaying;
    }
    void Finish() {
        auto done = std::move(completion);
        Stop();
        Check(bool(done), "missing foreground completion");
        done(true);
    }
    DoneCallback completion;
    std::string current;
};

class Answer final : public audio::ISpeechToText {
public:
    bool Start() override { return true; }
    void Stop() override {}
    void Reset() override { done = false; }
    void BeginUtterance(bool guard) override { Reset(); protect_chime = guard; ++begins; }
    void AcceptWaveform(const std::int16_t*, std::size_t n) override { done = n != 0; }
    void InputFinished() override {}
    bool IsFinal() const override { return done; }
    std::string Result() const override { return "yes"; }
    bool done = false;
    std::atomic<bool> protect_chime{false};
    std::atomic<unsigned> begins{0};
};

void Conversation(const std::filesystem::path& models) {
    state::ServerState state("/tmp/simulated-device/network.json");
    state.continue_conversation_delay_ns = 0;
    state.has_voice_client = [] { return true; };
    std::vector<HomeassistantActionRequest> actions;
    state.broadcast = [&](std::uint32_t type, const google::protobuf::MessageLite& msg) {
        if (type == proto::kIdHomeassistantActionRequest)
            actions.push_back(static_cast<const HomeassistantActionRequest&>(msg));
        return true;
    };
    audio::PcmRingBuffer ring(32000), wake_ring(32000), local_input(32000);
    audio::WakeWordEngine wake(wake_ring);
    Player foreground, music;
    satellite::Satellite voice(state, ring, wake, &foreground, music, {});
    auto recognizer = std::make_unique<Answer>();
    const auto& answer = *recognizer;
    satellite::LocalStt stt(std::move(recognizer), local_input, {});
    audio::SpeechEngineManager engines({}, {(models / "tts/espeak-ng-data").string(),
                                             (models / "tts/amy").string()}, true, 120);
    satellite::LocalTts tts(engines, 1.f);
    Check(tts.Start(), "local TTS worker did not start");
    stt.Start();
    WaitUntil([&] { return stt.Ready() && !tts.Busy(); }, "worker initialization timed out");
    satellite::LocalVoiceConfig cfg;
    cfg.stt = &stt;
    cfg.tts = &tts;
    voice.EnableLocalVoice(cfg);

    const auto wake_up = [&] {
        voice.OnWakeDetected("model", 0.99f);
        voice.OnLoopTick();
        foreground.Finish();  // wake chime completed
    };
    const auto turn = [&](unsigned n, const char* expected_id, bool follow) {
        WaitUntil([&] {
            voice.OnLoopTick();
            return answer.begins.load() == n;
        }, "next listening window never opened");
        Check(answer.protect_chime == (n == 1 || n == 4), "wrong onset guard for listening window");
        std::int16_t frames[1600]{};
        local_input.Write(frames, 1600);
        WaitUntil([&] {
            voice.OnLoopTick();
            return actions.size() == n;
        }, "missing local HA action");
        std::string actual;
        for (const auto& kv : actions.back().data())
            if (kv.key() == "conversation_id") actual = kv.value();
        Check(actual == expected_id, "wrong HA conversation_id on local action");
        HomeassistantActionResponse response;
        response.set_call_id(actions.back().call_id());
        response.set_success(true);
        response.set_response_data(std::string(R"({"response":{"conversation_id":"one","continue_conversation":)") +
            (follow ? "true" : "false") + R"(,"response":{"speech":{"plain":{"speech":"Okay."}}}}})");
        voice.HandleMessage(proto::kIdHomeassistantActionResponse, response);
        WaitUntil([&] {
            voice.OnLoopTick();
            return foreground.current.find("/reply-") != std::string::npos;
        }, "local reply did not reach playback");
        if (n == 4) {
            const auto file = foreground.current;
            voice.OnVoiceUnsubscribed();
            Check(foreground.current == file, "voice unsubscribe interrupted local reply");
        }
        foreground.Finish();
    };
    wake_up();
    turn(1, "", true);
    turn(2, "one", true);
    turn(3, "one", false);
    Check(voice.IsIdle(), "final reply did not close the conversation");
    std::this_thread::sleep_for(std::chrono::seconds(2));  // ordinary wake refractory period
    wake_up();
    turn(4, "", true);
    voice.OnLoopTick();
    Check(voice.IsIdle() && answer.begins == 4, "unsubscribed local reply reopened the microphone");
    voice.StopLocalVoice();
}

void ShortAnswer(audio::ISpeechToText& engine, const std::string& input, const char* expected) {
    std::ifstream file(input, std::ios::binary | std::ios::ate);
    const auto bytes = file.tellg();
    Check(file.good() && bytes > 0 && bytes < 16000, "expected a short 16 kHz reply");
    std::vector<std::int16_t> word(static_cast<std::size_t>(bytes) / 2);
    file.seekg(0);
    file.read(reinterpret_cast<char*>(word.data()), bytes);
    Check(file.good(), "failed to read test PCM");
    for (int delay_ms : {0, 200, 800}) {
        engine.BeginUtterance(false);
        std::vector<std::int16_t> pcm(delay_ms * 16, 0);
        pcm.insert(pcm.end(), word.begin(), word.end());
        pcm.resize(pcm.size() + 16000);
        engine.AcceptWaveform(pcm.data(), pcm.size());
        Check(engine.IsFinal(), "short answer never reached the decoder after trailing silence");
        const auto result = engine.Result();
        std::fprintf(stderr, "short reply at %d ms -> %s\n", delay_ms, result.c_str());
        // Punctuation may vary, but a short answer must reach HA exactly once.
        std::string token;
        unsigned matches = 0;
        for (unsigned char c : result + " ") {
            if (std::isalpha(c)) token.push_back(static_cast<char>(std::tolower(c)));
            else if (!token.empty()) {
                Check(token == expected, "short answer was transcribed incorrectly");
                token.clear();
                ++matches;
            }
        }
        Check(matches == 1, "expected one short answer");
    }
}
void PlaybackOnly(audio::ISpeechToText& engine) {
    engine.BeginUtterance(true);
    std::vector<std::int16_t> chime(300 * 16, 3000);
    engine.AcceptWaveform(chime.data(), chime.size());
    engine.InputFinished();
    Check(engine.Result().empty(), "wake chime transcribed as a command");
    engine.BeginUtterance(false);
    std::vector<std::int16_t> tail(40 * 16, 3000);
    tail.resize(16000);
    engine.AcceptWaveform(tail.data(), tail.size());
    engine.InputFinished();
    Check(engine.Result().empty(), "short residual playback tail transcribed");
}
}

int main() {
    const char* models = std::getenv("LVA_TEST_MODELS");
    Check(models, "run with run_local_conversation.sh");
    Conversation(models);
    audio::WhisperStt::Config cfg;
    cfg.model_path = (std::filesystem::path(models) / "stt/ggml-tiny.en-q5_1.bin").string();
    audio::SpeechEngineManager engines(cfg, {}, true, 120);
    auto engine = engines.NewLocalStt();
    Check(engine->Start(), "Whisper model failed to load");
    ShortAnswer(*engine, "/tmp/immediate-yes.raw", "yes");
    ShortAnswer(*engine, "/tmp/yes.raw", "yes");
    ShortAnswer(*engine, "/tmp/no.raw", "no");
    PlaybackOnly(*engine);
    engine->Stop();
}
