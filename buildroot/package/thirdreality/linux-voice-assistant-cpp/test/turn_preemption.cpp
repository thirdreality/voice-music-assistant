#include <atomic>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <thread>
#include <utility>

#include "api.pb.h"
#include "audio/IAudioPlayer.h"
#include "audio/ISpeechToText.h"
#include "audio/PcmRingBuffer.h"
#include "audio/WakeWordEngine.h"
#include "protocol/MessageRegistry.h"
#include "satellite/LocalStt.h"
#include "satellite/Satellite.h"
#include "state/ServerState.h"

using namespace lva;

namespace {

void Check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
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
        if (done) done(true);
    }
    DoneCallback completion;
    std::string current;
};

class Recognizer final : public audio::ISpeechToText {
public:
    bool Start() override { return true; }
    void Stop() override {}
    void Reset() override {}
    void AcceptWaveform(const std::int16_t*, std::size_t count) override { samples += count; }
    void InputFinished() override {}
    bool IsFinal() const override { return false; }
    std::string Result() const override { return {}; }
    std::atomic<unsigned> samples{0};
};

struct Speaker {
    state::ServerState state;
    audio::PcmRingBuffer input{32000}, wake_input{32000};
    audio::WakeWordEngine engine{wake_input};
    Player foreground, music;
    satellite::Satellite voice{state, input, engine, &foreground, music, {}};
    int starts = 0, stops = 0, completions = 0;

    Speaker() {
        state.continue_conversation_delay_ns = 0;
        state.has_voice_client = [] { return true; };
        state.broadcast = [this](std::uint32_t type, const google::protobuf::MessageLite& msg) {
            if (type == proto::kIdVoiceAssistantRequest) {
                if (static_cast<const VoiceAssistantRequest&>(msg).start()) ++starts;
                else ++stops;
            } else if (type == proto::kIdVoiceAssistantAnnounceFinished) {
                ++completions;
            }
            return true;
        };
    }
    void Wake() {
        voice.OnWakeDetected("test", 0.99f);
        voice.OnLoopTick();
    }
    void Event(VoiceAssistantEvent type, std::string url = {}) {
        VoiceAssistantEventResponse msg;
        msg.set_event_type(type);
        if (!url.empty()) {
            auto* field = msg.add_data();
            field->set_name("url");
            field->set_value(url);
        }
        voice.HandleMessage(proto::kIdVoiceAssistantEventResponse, msg);
    }
    void Announce(const char* media, bool follow = false) {
        VoiceAssistantAnnounceRequest msg;
        msg.set_media_id(media);
        msg.set_start_conversation(follow);
        voice.HandleMessage(proto::kIdVoiceAssistantAnnounceRequest, msg);
    }
};

template<typename Predicate>
void WaitUntil(Predicate ready, const char* message) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!ready() && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    Check(ready(), message);
}

void TestTimer(bool wake_to_silence) {
    Speaker s;
    auto recognizer = std::make_unique<Recognizer>();
    const auto& input = *recognizer;
    satellite::LocalStt stt(std::move(recognizer), s.input, {});
    stt.Start();
    WaitUntil([&] { return stt.Ready(); }, "local recognizer unavailable");
    satellite::LocalVoiceConfig config;
    config.stt = &stt;
    s.voice.EnableLocalVoice(config);
    s.Wake();
    auto old_chime = s.foreground.completion;
    Check(bool(old_chime), "missing initial chime");
    VoiceAssistantTimerEventResponse timer;
    timer.set_timer_id("kitchen");
    timer.set_event_type(VOICE_ASSISTANT_TIMER_FINISHED);
    s.voice.HandleMessage(proto::kIdVoiceAssistantTimerEventResponse, timer);
    auto old_ring = s.foreground.completion;
    Check(s.foreground.current.find("timer") != std::string::npos, "timer did not take over");
    if (!wake_to_silence) {
        s.voice.OnStopDetected();
        s.voice.OnLoopTick();
        Check(s.voice.IsIdle(), "stopping timer left the original local turn active");
    }
    s.Wake();
    Check(s.foreground.current.find("wake") != std::string::npos, "one new wake must start listening");
    old_chime(true);
    old_ring(true);
    Check(s.foreground.current.find("wake") != std::string::npos, "retired callback replaced new chime");
    s.foreground.Finish();
    std::int16_t pcm[1600]{};
    s.input.Write(pcm, 1600);
    WaitUntil([&] { return input.samples.load() > 0; }, "new wake never reached local STT");
    s.voice.StopLocalVoice();
}

void TestLateEvents(bool cancelled_before_start) {
    Speaker s;
    s.Wake();
    if (!cancelled_before_start) {
        s.foreground.Finish();
        s.Event(VOICE_ASSISTANT_RUN_START);
        s.Event(VOICE_ASSISTANT_STT_VAD_END);
    }
    s.Announce("new-announcement", true);
    Check(s.stops == 1 && s.foreground.current == "new-announcement", "old run was not cancelled once");
    if (cancelled_before_start) s.Event(VOICE_ASSISTANT_RUN_START);
    s.Event(VOICE_ASSISTANT_TTS_END, "stale-speech");
    s.Event(VOICE_ASSISTANT_RUN_END);
    Check(s.foreground.current == "new-announcement" && s.completions == 0,
          "old HA run stole or completed the announcement");
    auto late_completion = s.foreground.completion;
    s.foreground.Finish();
    s.voice.OnLoopTick();
    Check(s.starts == 2 && s.completions == 1, "new listening request missing");
    s.Event(VOICE_ASSISTANT_RUN_END);
    s.Event(VOICE_ASSISTANT_RUN_START);
    s.Event(VOICE_ASSISTANT_TTS_END, "new-speech");
    late_completion(true);
    Check(s.foreground.current == "new-speech" && s.completions == 1, "stale callback ended new speech");
    s.Event(VOICE_ASSISTANT_RUN_END);
    s.foreground.Finish();
    Check(s.voice.IsIdle() && s.completions == 2, "new run failed to complete once");
}

}  // namespace

int main() {
    for (int i = 0; i < 10; ++i) {
        TestTimer(true);
        TestTimer(false);
        TestLateEvents(true);
        TestLateEvents(false);
    }
    std::puts("PASS: four preemption sequences x 10, including late HA events and playback callbacks.");
}
