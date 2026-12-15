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
    VoiceAssistantRequest last_start;
    size_t pcm_bytes = 0;

    Speaker() {
        state.continue_conversation_delay_ns = 0;
        state.has_voice_client = [] { return true; };
        state.broadcast = [this](std::uint32_t type, const google::protobuf::MessageLite& msg) {
            if (type == proto::kIdVoiceAssistantAudio) {
                const auto& audio = static_cast<const VoiceAssistantAudio&>(msg);
                pcm_bytes += audio.data().size() + audio.data2().size();
            }
            if (type == proto::kIdVoiceAssistantRequest) {
                const auto& request = static_cast<const VoiceAssistantRequest&>(msg);
                if (request.start()) {
                    last_start = request;
                    ++starts;
                } else ++stops;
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
    void Event(VoiceAssistantEvent type, std::string url = {}, bool follow = false) {
        VoiceAssistantEventResponse msg;
        msg.set_event_type(type);
        if (follow) {
            auto* field = msg.add_data();
            field->set_name("continue_conversation");
            field->set_value("1");
        }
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

void TestTranscriptionWait() {
    Speaker s;
    s.Wake();
    s.foreground.Finish();
    s.Event(VOICE_ASSISTANT_RUN_START);
    s.Event(VOICE_ASSISTANT_STT_VAD_START);
    std::int16_t pcm[1600]{};
    s.input.Write(pcm, 1600);
    s.voice.OnLoopTick();
    const auto delivered = s.pcm_bytes;
    Check(delivered > 0, "missing audio before VAD end");
    const auto& metrics = s.state.voice_diagnostics;
    Check(metrics.enhanced_peak_pct == 0 && !metrics.raw_peak_pct &&
          !metrics.transcription_ms, "mono silence must differ from missing data");
    s.Event(VOICE_ASSISTANT_STT_VAD_END);
    s.Event(VOICE_ASSISTANT_STT_VAD_END);
    s.input.Write(pcm, 1600);
    s.voice.OnLoopTick();
    Check(s.pcm_bytes == delivered && !s.voice.IsIdle(), "streamed while awaiting STT");
    s.Event(VOICE_ASSISTANT_STT_END);
    s.Event(VOICE_ASSISTANT_INTENT_START);
    s.Event(VOICE_ASSISTANT_RUN_END);
    s.voice.OnLoopTick();
    Check(s.starts == 1 && s.voice.IsIdle(), "transcription left turn active");
    Check(metrics.transcription_ms.has_value(), "missing VAD to transcription time");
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

void TestQuestion(bool local, bool muted) {
    Speaker s;
    satellite::LocalStt stt(std::make_unique<Recognizer>(), s.wake_input, {});
    if (local) {
        stt.Start();
        WaitUntil([&] { return stt.Ready(); }, "local recognizer failed");
        satellite::LocalVoiceConfig cfg;
        cfg.stt = &stt;
        s.voice.EnableLocalVoice(cfg);
    }
    s.state.preferences.voice_backend = local ? "local" : "ha";
    s.state.mic_muted = muted;
    s.Announce("question", true);
    Check(s.foreground.current == "question", "question prompt did not play");
    s.foreground.Finish();
    s.voice.OnLoopTick();
    Check(s.starts == 1, "no Core answer run");
    s.Event(VOICE_ASSISTANT_RUN_START);
    std::int16_t sample = 1200;
    s.input.Write(&sample, 1);
    s.voice.OnLoopTick();
    const bool supported = !local && !muted;
    Check((s.pcm_bytes > 0) == supported, "microphone routed to wrong processor");
    Check(s.stops == !supported, "no no-answer abort or unexpected abort");
    if (supported) {
        s.Event(VOICE_ASSISTANT_STT_VAD_END);
        s.Event(VOICE_ASSISTANT_STT_END);
    }
    s.Event(VOICE_ASSISTANT_RUN_END);
    Check(s.voice.IsIdle(), "question did not finish");
    if (local && !muted) {
        s.Wake();
        Check(s.starts == 1, "new local wake streamed to HA");
    }
    if (local) s.voice.StopLocalVoice();
}

void TestQuestionOwnerDuringSettle(bool same_owner, bool mute) {
    Speaker s;
    bool old_owner = true;
    unsigned receipts = 0;
    s.state.announcement_receipt = [&](bool ok, bool question) {
        Check(ok && question, "question completion lost its original request");
        ++receipts;
        return old_owner;
    };
    s.Announce("question", true);
    s.foreground.Finish();
    Check(receipts == 0 && s.starts == 0, "Core left the bounded wait before settling");
    s.voice.OnVoiceUnsubscribed();
    old_owner = same_owner;
    if (mute) {
        s.state.mic_muted = true;
        s.voice.OnMicMuted();
    }
    s.voice.OnLoopTick();
    Check(receipts == 1 && s.starts == same_owner, "answer run followed a replacement owner");
    s.Event(VOICE_ASSISTANT_RUN_START);
    std::int16_t input = 1234;
    s.input.Write(&input, 1);
    s.voice.OnLoopTick();
    Check((s.pcm_bytes > 0) == (same_owner && !mute), "wrong owner or muted question received audio");
    Check(s.stops == (same_owner && mute), "declined question failed to abort");
}

void TestAbandonedConfiguration() {
    Speaker s;
    unsigned responses = 0;
    s.state.broadcast = [&](std::uint32_t type, const google::protobuf::MessageLite&) {
        if (type == proto::kIdVoiceAssistantConfigurationResponse) ++responses;
        return true;
    };
    s.state.preferences.active_wake_words = {"old"};
    // An empty selection is a valid request to clear the active models.
    s.voice.HandleMessage(proto::kIdVoiceAssistantSetConfiguration, VoiceAssistantSetConfiguration{});
    s.voice.HandleMessage(proto::kIdVoiceAssistantConfigurationRequest, VoiceAssistantConfigurationRequest{});
    Check(responses == 0, "GET did not wait for the pending model change");
    s.voice.OnVoiceUnsubscribed();
    // The next owner's GET may still have to await retirement of the old worker.
    s.voice.HandleMessage(proto::kIdVoiceAssistantConfigurationRequest, VoiceAssistantConfigurationRequest{});
    WaitUntil([&]{ s.voice.OnLoopTick(); return responses > 0; }, "new owner's GET did not complete");
    Check(s.state.preferences.active_wake_words.size() == 1 &&
          s.state.preferences.active_wake_words.front() == "old" && responses == 1,
          "abandoned model selection reached the new owner");
}

void TestVoiceUnsubscribe() {
    Speaker s;
    s.music.Play("music", {});
    s.Announce("notice");
    s.voice.OnVoiceUnsubscribed();
    Check(s.foreground.current == "notice" && s.music.current == "music", "unsubscribe interrupted playback");
    s.foreground.Finish();
    Check(s.voice.IsIdle() && s.completions == 1, "detached announcement did not finish once");
    VoiceAssistantTimerEventResponse timer;
    timer.set_timer_id("kitchen");
    timer.set_event_type(VOICE_ASSISTANT_TIMER_FINISHED);
    s.voice.HandleMessage(proto::kIdVoiceAssistantTimerEventResponse, timer);
    s.voice.OnVoiceUnsubscribed();
    Check(s.foreground.current.find("timer") != std::string::npos, "unsubscribe stopped timer");
    s.voice.OnStopDetected();
    s.voice.OnLoopTick();
    s.Wake();
    s.voice.OnVoiceUnsubscribed();
    Check(s.voice.IsIdle() && s.foreground.current.empty(), "unsubscribe preserved a stale wake chime");
    Check(s.music.current == "music", "unsubscribe stopped music");
}

void TestMissingModel() {
    Speaker s;
    s.state.preferences.voice_backend = "local";
    s.Wake();
    std::int16_t sample = 1000;
    s.input.Write(&sample, 1);
    s.voice.OnLoopTick();
    Check(s.starts == 0 && s.pcm_bytes == 0 && s.voice.IsIdle(),
          "missing local model leaked ordinary wake to HA");
    s.Announce("question", true);
    s.foreground.Finish();
    s.voice.OnLoopTick();
    s.Event(VOICE_ASSISTANT_RUN_START);
    s.input.Write(&sample, 1);
    s.voice.OnLoopTick();
    Check(s.pcm_bytes == 0, "missing model bypassed question policy");
    s.Event(VOICE_ASSISTANT_RUN_END);
    Check(s.voice.IsIdle(), "missing-model question stuck");
}

void MuteDuringHaAnswer(bool after_start) {
    Speaker s;
    s.Announce("question", true);
    s.foreground.Finish();
    s.voice.OnLoopTick();
    if (after_start) s.Event(VOICE_ASSISTANT_RUN_START);
    s.state.mic_muted = true;
    s.voice.OnMicMuted();
    if (!after_start) s.Event(VOICE_ASSISTANT_RUN_START);
    s.Event(VOICE_ASSISTANT_RUN_END);
    Check(s.starts == 1 && s.stops == 1 && s.pcm_bytes == 0 && s.voice.IsIdle(),
          "muted answer never closed its HA run");
}

void SwitchToLocalBeforeListening() {
    Speaker s;
    s.state.preferences.voice_backend = "ha";
    s.Announce("question", true);
    s.foreground.Finish();
    s.state.preferences.voice_backend = "local";
    s.voice.OnLoopTick();
    s.Event(VOICE_ASSISTANT_RUN_START);
    s.Event(VOICE_ASSISTANT_RUN_END);
    Check(s.starts == 1 && s.stops == 1 && s.pcm_bytes == 0 && s.voice.IsIdle(),
          "switch to local should finish the pending question without PCM");
}

void MuteDuringSettle() {
    Speaker s;
    s.state.continue_conversation_delay_ns = 2000000000;
    s.Announce("question", true);
    s.foreground.Finish();
    Check(s.starts == 0, "early microphone request");
    s.state.mic_muted = true;
    s.voice.OnMicMuted();
    s.Event(VOICE_ASSISTANT_RUN_START);
    s.Event(VOICE_ASSISTANT_RUN_END);
    Check(s.starts == 1 && s.stops == 1 && s.pcm_bytes == 0, "muted wait left a question pending");
    Check(s.voice.IsIdle(), "muted question did not return to idle");
}

void HaReply(Speaker& s, bool tts) {
    s.Event(VOICE_ASSISTANT_RUN_START);
    s.Event(VOICE_ASSISTANT_STT_START);
    s.Event(VOICE_ASSISTANT_STT_END);
    s.Event(VOICE_ASSISTANT_INTENT_END, {}, true);
    if (tts) s.Event(VOICE_ASSISTANT_TTS_END, "short-reply");
    s.Event(VOICE_ASSISTANT_RUN_END);
}

void TestSingleWakeContinuation() {
    Speaker s;
    s.state.preferences.active_wake_words = {"test"};
    s.state.preferences.ha_audio_gain_mode = "Auto";
    std::vector<std::int16_t> audio(6400);
    for (int i = 1600; i < 6400; ++i) audio[i] = i % 2 ? 700 : -700;
    s.input.Write(audio.data(), audio.size());
    s.Wake();
    Check(s.last_start.audio_settings().volume_multiplier() == 1.5f, "automatic request gain");
    s.state.preferences.ha_audio_gain_mode = "Manual";
    s.state.preferences.ha_audio_multiplier = 1.25;
    Check(s.starts == 1 && s.last_start.wake_word_phrase() == "test", "missing real wake");
    s.foreground.Finish();
    for (bool tts : {false, true}) {
        const int before = s.starts;
        HaReply(s, tts);
        if (tts) s.foreground.Finish();
        s.voice.OnLoopTick();
        Check(s.last_start.audio_settings().volume_multiplier() == 1.25f &&
              s.state.voice_diagnostics.gain == 1.25f, "continuation did not refresh multiplier");
        Check(s.starts == before + 1 && s.last_start.wake_word_phrase().empty() &&
              s.last_start.wake_word_id().empty() && !s.last_start.wake_word_audio_bytes() &&
              !s.last_start.wake_word_audio_bytes2(), "continuation repeated a real wake");
    }
}

void TestRoutedContinuation() {
    Speaker s, slow, disconnected;
    for (auto* speaker : {&s, &slow, &disconnected}) {
        speaker->state.preferences.active_wake_words = {"other", "test"};
        speaker->Wake();
        speaker->foreground.Finish();
    }
    HaReply(slow, true);  // Keep playing until after the cooldown.
    std::int16_t old_audio[80]{}, reply[320]{};
    HaReply(disconnected, false);
    disconnected.voice.OnLoopTick();
    disconnected.input.Write(reply, 320);
    disconnected.voice.OnVoiceUnsubscribed();
    Check(disconnected.input.Size() == 0, "unsubscribe retained a pending answer");

    HaReply(s, true);
    s.input.Write(old_audio, 80);
    s.foreground.Finish();
    const auto started = std::chrono::steady_clock::now();
    s.voice.OnLoopTick();
    Check(s.input.Size() == 0, "TTS leaked into the pending answer");
    s.input.Write(reply, 320);
    s.voice.OnLoopTick();
    Check(s.starts == 1 && s.pcm_bytes == 0, "second assistant started during cooldown");
    std::this_thread::sleep_until(started + std::chrono::milliseconds(1500));
    s.voice.OnLoopTick();
    Check(s.starts == 1 && s.pcm_bytes == 0, "second assistant started too soon");
    std::this_thread::sleep_until(started + std::chrono::milliseconds(2100));
    s.voice.OnLoopTick();
    Check(s.starts == 2 && s.last_start.wake_word_phrase() == "test" &&
          s.pcm_bytes == sizeof(reply), "wrong assistant or lost early answer");
    slow.foreground.Finish();
    slow.voice.OnLoopTick();
    Check(slow.starts == 2 && slow.last_start.wake_word_phrase() == "test",
          "long TTS incurred another cooldown");
    disconnected.voice.OnLoopTick();
    Check(disconnected.voice.IsIdle() && disconnected.starts == 1 &&
          disconnected.pcm_bytes == 0, "unsubscribed answer resumed");

    HaReply(s, false);
    s.voice.OnLoopTick();
    Check(s.starts == 2, "third turn ignored renewed cooldown");
    s.input.Write(reply, 320);
    s.state.mic_muted = true;
    s.voice.OnMicMuted();
    s.voice.OnLoopTick();
    Check(s.voice.IsIdle() && s.starts == 2 && s.input.Size() == 0 &&
          s.pcm_bytes == sizeof(reply), "mute did not cancel pending answer");
}
}  // namespace

int main() {
    TestTranscriptionWait();
    TestSingleWakeContinuation();
    TestRoutedContinuation();
    std::puts("PASS automatic follow-up, routed cooldown, buffered reply and mute");
    for (int i = 0; i < 10; ++i) {
        TestTimer(true);
        TestTimer(false);
        TestLateEvents(true);
        TestLateEvents(false);
    }
    TestAbandonedConfiguration();
    TestVoiceUnsubscribe();
    TestQuestionOwnerDuringSettle(true, false);
    TestQuestionOwnerDuringSettle(true, true);
    TestQuestionOwnerDuringSettle(false, false);
    for (bool local : {false, true}) {
        TestQuestion(local, false);
        TestQuestion(local, true);
    }
    TestMissingModel();
    SwitchToLocalBeforeListening();
    MuteDuringSettle();
    MuteDuringHaAnswer(false);
    MuteDuringHaAnswer(true);
    std::puts("HA question routing, strict-local refusal, mic mute and independent wake: PASS");
    std::puts("PASS: four preemption sequences x 10, including late HA events and playback callbacks.");
}
