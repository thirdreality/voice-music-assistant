#include <cassert>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>

#include "state/ServerState.h"
#include "tr/LedRing.h"
#include "tr/MicMuteGpio.h"
#include "tr/SoundConfWatcher.h"

// The host fixture uses a regular file for GPIO and has no LED controller.
namespace lva::tr { void Show(LedState) {} }

int main(int argc, char** argv) {
    assert(argc == 2);
    const std::filesystem::path dir(argv[1]);
    const auto sound = dir / "sound.json";
    const auto gpio = dir / "gpio";
    const auto write_json = [&](const std::string& json) { std::ofstream(sound) << json; };
    for (const bool initially_muted : {false, true}) {
        for (const auto* json : {"{\"volume\":10}", "{\"volume\":10,\"mic_mute\":null}",
                                 "{\"volume\":10,\"mic_mute\":2,\"thinking_sound\":{}}",
                                 "{\"volume\":10,\"mic_mute\":\"1junk\",\"sendspin_enabled\":[]}"}) {
            write_json(json);
            lva::state::ServerState state(dir / "network.json");
            state.preferences = lva::state::Preferences::ForPath(sound);
            state.preferences.set_mic_muted(initially_muted);
            state.mic_muted = initially_muted;
            state.preferences_path = sound;
            assert(state.StartPreferencesWriter());
            int toggles = 0;
            lva::state::ServerState::PreferenceEffects effects;
            effects.mute_sound = [&](bool) { ++toggles; };
            state.SetPreferenceEffects(std::move(effects));
            lva::tr::SoundConfWatcher watcher(state, sound);
            watcher.Poll();
            assert(state.mic_muted == initially_muted && toggles == 0);
            assert(state.volume == 0.1);
            assert(state.StopPreferencesWriter());
        }
    }

    for (const auto* value : {"0", "1", "\"0\"", "\"1\"", "true", "false"}) {
        write_json("{\"mic_mute\":" + std::string(value) + "}");
        lva::state::ServerState state(dir / "network.json");
        const bool expected = std::string(value) == "0" || std::string(value) == "\"0\"" ||
                              std::string(value) == "false";
        state.preferences = lva::state::Preferences::ForPath(sound);
        state.preferences.set_mic_muted(!expected);
        state.mic_muted = !expected;
        state.preferences_path = sound;
        assert(state.StartPreferencesWriter());
        lva::tr::SoundConfWatcher watcher(state, sound);
        watcher.Poll();
        assert(state.mic_muted == expected);
        assert(state.StopPreferencesWriter());
        assert(lva::state::Preferences::LoadFromFile(sound).is_mic_muted() == expected);
    }

    for (const auto* value : {"{", "[]", "", "{\"mic_mute\":\"broken\"}", "{\"volume\":10}"}) {
        write_json(value);
        lva::state::ServerState state(dir / "network.json");
        state.preferences = lva::state::Preferences::LoadFromFile(sound);
        state.mic_muted = state.preferences.is_mic_muted();
        assert(state.mic_muted);
        std::ofstream(gpio) << 1;
        lva::tr::MicMuteGpio pin(state, gpio.string());
        assert(pin.ReadAndApplyOnce());
        int raw = -1;
        std::ifstream(gpio) >> raw;
        assert(raw == 0 && state.mic_muted);
    }
}
