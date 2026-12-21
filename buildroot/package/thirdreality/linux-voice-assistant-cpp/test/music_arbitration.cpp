#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <filesystem>
#include <stdexcept>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include "api.pb.h"
#include "audio/IAudioPlayer.h"
#include "audio/PcmRingBuffer.h"
#include "audio/WakeWordEngine.h"
#include "entities/MediaPlayerEntity.h"
#include "protocol/MessageRegistry.h"
#include "satellite/Satellite.h"
#include "state/ServerState.h"

using namespace lva;

namespace {
void Check(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

class Player final : public audio::IAudioPlayer {
public:
    bool Play(const std::string&, DoneCallback cb = {}) override {
        done = std::move(cb);
        Change(audio::PlayerState::kPlaying);
        return true;
    }
    void Stop() override { done = {}; Change(audio::PlayerState::kIdle); }
    void Finish(bool ok) {
        auto cb = std::move(done);
        Change(ok ? audio::PlayerState::kIdle : audio::PlayerState::kError);
        if (cb) cb(ok);
    }
    void Pause() override { Change(audio::PlayerState::kPaused); }
    void Resume() override { Change(audio::PlayerState::kPlaying); }
    void SetGain(double value) override { gains.push_back(value); }
    audio::PlayerState State() const override { return state; }
    void SetStateChangedCallback(StateChangedCallback cb) override { observer = std::move(cb); }
    std::vector<double> gains;
private:
    void Change(audio::PlayerState next) {
        state = next;
        if (observer) observer(next);
    }
    DoneCallback done;
    StateChangedCallback observer;
    audio::PlayerState state = audio::PlayerState::kIdle;
};

struct Speaker {
    state::ServerState state;
    audio::PcmRingBuffer mic{32000}, wake{32000};
    audio::WakeWordEngine engine{wake};
    Player background, foreground;
    entities::MediaPlayerEntity media{17, state, &background, &foreground, nullptr};
    std::vector<double> sendspin_duck;
    satellite::Satellite voice{state, mic, engine, &foreground, background,
                               [this](double level) { sendspin_duck.push_back(level); }};
    Speaker() {
        media.SetVoiceActions({
            .owns_announcement = [this] { return voice.OwnsAnnouncePlayback(); },
            .prepare_announcement = [this] { voice.PrepareForMediaAnnouncement(); },
            .foreground_playing = [this](bool playing) { voice.SetForegroundPlaying(playing); },
        });
        state.has_voice_client = [] { return true; };
        state.broadcast = [](auto, const auto&) { return true; };
        background.Play("music");
    }
    void Event(VoiceAssistantEvent type) {
        VoiceAssistantEventResponse event;
        event.set_event_type(type);
        voice.HandleMessage(proto::kIdVoiceAssistantEventResponse, event);
    }
    void Timer(VoiceAssistantTimerEvent type) {
        VoiceAssistantTimerEventResponse event;
        event.set_timer_id("tea");
        event.set_event_type(type);
        voice.HandleMessage(proto::kIdVoiceAssistantTimerEventResponse, event);
    }
    void Command(MediaPlayerCommandRequest cmd) {
        cmd.set_key(17);
        media.OnCommand(cmd, proto::kIdMediaPlayerCommandRequest, [](auto, const auto&) {});
    }
    void Announce() {
        MediaPlayerCommandRequest cmd;
        cmd.set_has_media_url(true);
        cmd.set_media_url("notice");
        cmd.set_has_announcement(true);
        cmd.set_announcement(true);
        Command(cmd);
    }
    void CheckDucked() {
        Check(!background.gains.empty() && std::abs(background.gains.back() - .1) < .0001 &&
              !sendspin_duck.empty() && sendspin_duck.back() == 1., "an active owner lost attenuation");
    }
    void FinishRamp() {
        voice.OnLoopTick();
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        voice.OnLoopTick();
        Check(background.gains.back() > .1 && background.gains.back() < 1 &&
              sendspin_duck.back() > 0 && sendspin_duck.back() < 1, "missing fade");
        std::this_thread::sleep_for(std::chrono::milliseconds(900));
        voice.OnLoopTick();
        voice.OnLoopTick();
        Check(background.gains.back() == 1 && sendspin_duck.back() == 0 &&
              std::count(background.gains.begin(), background.gains.end(), 1.) == 1 &&
              std::count(sendspin_duck.begin(), sendspin_duck.end(), 0.) == 1,
              "last owner did not restore both sources exactly once");
    }
};

void Overlap(bool timer_first) {
    Speaker s;
    s.voice.OnWakeDetected("test", 1.);
    s.voice.OnLoopTick();
    s.foreground.Finish(true);
    s.Event(VOICE_ASSISTANT_RUN_START);
    s.Timer(VOICE_ASSISTANT_TIMER_FINISHED);
    s.background.Pause();
    if (timer_first) {
        s.Timer(VOICE_ASSISTANT_TIMER_CANCELLED);
        s.CheckDucked();
        s.Event(VOICE_ASSISTANT_RUN_END);
    } else {
        s.Event(VOICE_ASSISTANT_RUN_END);
        s.CheckDucked();
        s.Timer(VOICE_ASSISTANT_TIMER_CANCELLED);
    }
    s.FinishRamp();
    Check(s.background.State() == audio::PlayerState::kPaused, "duck release resumed paused music");
}

void Announcement(bool success) {
    Speaker s;
    s.Announce();
    s.CheckDucked();
    s.media.PausePlayback();
    Check(!s.media.IsPlaying() && s.background.State() == audio::PlayerState::kPlaying &&
          s.foreground.State() == audio::PlayerState::kPaused, "tap paused wrong source");
    s.media.ResumePlayback();
    Check(s.foreground.State() == audio::PlayerState::kPlaying, "tap failed to resume announcement");
    s.CheckDucked();
    s.foreground.Finish(success);
    s.FinishRamp();
}

void Volume() {
    Speaker s;
    auto& state = s.state;
    const auto dir = std::filesystem::temp_directory_path() / ("lva-volume-" + std::to_string(getpid()));
    std::filesystem::create_directories(dir);
    state.preferences_path = dir / "sound.json";
    state.preferences = state::Preferences::ForPath(state.preferences_path);
    Check(state.StartPreferencesWriter(), "cannot start preference writer");
    std::vector<double> outputs;
    state::ServerState::PreferenceEffects effects;
    effects.volume_changed = [&](double effective) { outputs.push_back(effective); };
    state.SetPreferenceEffects(std::move(effects));
    state.PersistVolume(.05);
    MediaPlayerCommandRequest cmd;
    cmd.set_has_command(true);
    cmd.set_command(MEDIA_PLAYER_COMMAND_MUTE);
    cmd.set_has_volume(true);
    cmd.set_volume(.1f);
    s.Command(cmd);
    Check(outputs.size() == 3 && outputs[1] == 0 && outputs.back() == 0 &&
          std::abs(state.volume - .1) < .0001 && !state.mic_muted, "mute/volume command raised output");
    state.PersistVolume(.08);  // panel or Sendspin volume change
    Check(outputs.back() == 0, "panel change undid media mute");
    state.StopPreferencesWriter();
    auto saved = state::Preferences::LoadFromFile(state.preferences_path);
    Check(saved.media_muted && saved.volume && std::abs(*saved.volume - .08) < .0001,
          "restart lost the independent requested volume and media mute");
    Check(state.StartPreferencesWriter(), "cannot restart writer");
    s.media.OnSendspinMuteRequest(false);
    Check(std::abs(outputs.back() - .08) < .0001 && !state.mic_muted, "incorrect unmute output");
    state.StopPreferencesWriter();
    std::filesystem::remove_all(dir);
}
}  // namespace

int main() {
    Overlap(true);
    Overlap(false);
    Announcement(true);
    Announcement(false);
    Volume();
    std::puts("PASS: both owner release orders, normal/error announcements, panel controls, media mute and restart.");
}
