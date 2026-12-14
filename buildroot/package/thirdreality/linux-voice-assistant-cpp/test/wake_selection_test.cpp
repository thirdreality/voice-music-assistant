#include <cmath>
#include <cstdlib>
#include <iostream>
#include <fstream>
#include "audio/WakeWordScanner.h"
#include "audio/WakeSelection.h"
#include "audio/WakeWordEngine.h"
#include "audio/MicroWakeWord.h"
#include "audio/OpenWakeWord.h"
#include "audio/PcmRingBuffer.h"
#include "state/Preferences.h"
#include "state/PreferencesWriter.h"

using namespace lva;

static void Check(bool ok, const char* reason) {
    if (!ok) { std::cerr << reason << std::endl; std::exit(1); }
}

static void TestStartupMerge(const std::filesystem::path& path) {
    std::ofstream(path) << R"({"mic_mute":1,"speech_boost_db":6})";
    auto prefs = state::Preferences::LoadFromFile(path);
    state::PreferencesWriter writer;
    Check(writer.Start(path, prefs), "start settings writer");
    // Hardware switches and the HA client may save while models are loading.
    std::ofstream(path) << R"({"mic_mute":0,"speech_boost_db":3,"media_muted":true})";
    prefs.stop_word_sensitivity = .7;
    Check(writer.Queue(prefs, true) && writer.Stop(), "flush startup settings");
    auto saved = state::Preferences::LoadFromFile(path);
    Check(saved.is_mic_muted() && saved.media_muted && saved.speech_boost_db == 3,
          "startup overwrote external edits");
    Check(!saved.mic_noise_default_applied() && saved.stop_word_sensitivity == .7,
          "missing startup defaults");
    for (bool explicit_edit : {false, true}) {
        std::ofstream(path) << R"({"active_wake_words":["old"]})";
        auto boot = state::Preferences::LoadFromFile(path);
        Check(writer.Start(path, boot), "restart writer");
        boot.active_wake_types = std::vector<std::string>{"micro"};
        boot.stop_word_sensitivity = .7;
        std::ofstream(path) << R"({"active_wake_words":["new"],"mic_noise_suppression":4,"stop_word_sensitivity":0.94})";
        Check(writer.Queue(boot, true), "queue boot defaults");
        if (explicit_edit) {
            boot.stop_word_sensitivity = .83;
            Check(writer.Queue(boot, false), "queue user edit");
        }
        Check(writer.Stop(), "flush boot race");
        auto merged = state::Preferences::LoadFromFile(path);
        Check(merged.mic_noise_suppression == 4 && !merged.active_wake_types &&
              merged.active_wake_words.at(0) == "new", "stale boot defaults replaced external settings");
        Check(merged.stop_word_sensitivity == (explicit_edit ? .83 : .94), "wrong same-field winner");
    }
    auto edited = saved;
    edited.speech_boost_db = 9;
    Check(edited.SaveFields(path, edited.ChangedFields(saved)), "save boost");
    Check(state::Preferences::LoadFromFile(path).speech_boost_db == 9, "boost lost on restart");
}

int main(int argc, char** argv) {
    Check(argc == 3, "supply the packaged wakeword directory and a temporary preference path");
    TestStartupMerge(argv[2]);
    const std::filesystem::path models = argv[1];
    const auto dir = models / "microwakeword";
    audio::PcmRingBuffer input(1024), linear(1024);
    audio::WakeWordEngine primary(input), shadow(linear);
    state::Preferences prefs = state::Preferences::ForPath(argv[2]);
    for (bool open_first : {false, true}) {
        audio::WakeSelection set;
        const auto micro = audio::FindWakeConfig(dir, "hey_jarvis", "micro");
        const auto open = audio::FindWakeConfig(dir, "hey_rhasspy", "open");
        Check(audio::LoadWakeSlot(set, open_first ? open : micro, true), "first model");
        Check(audio::LoadWakeSlot(set, open_first ? micro : open, true), "second model");
        Check(audio::LoadWakeSlot(set, micro, true) && set.ids.size() == 2, "deduplication");
        Check(!audio::LoadWakeSlot(set, audio::FindWakeConfig(dir,"okay_nabu"), true), "slot limit");
        const auto ids = set.ids;
        prefs.wake_word_1_sensitivity.reset();
        prefs.wake_word_2_sensitivity.reset();
        audio::InstallWakeSelection(std::move(set), primary, &shadow, prefs);
        Check(prefs.active_wake_words.front() == ids.front(), "slot order");
        Check(std::abs(*(open_first ? prefs.wake_word_2_sensitivity : prefs.wake_word_1_sensitivity) - .97) < .001,
              "manifest threshold");
        audio::SetWakeCutoff("hey_jarvis", .90f, primary, &shadow);
        Check(std::abs(shadow.SnapshotModels().front()->ProbabilityCutoff() - .40f * .90f / .97f) < .001, "shadow threshold");
        float previous = -1.f;
        for (int percent = 0; percent <= 100; ++percent) {
            const float setting = percent / 100.f;
            audio::SetWakeCutoff("hey_jarvis", setting, primary, &shadow);
            const float mapped = shadow.SnapshotModels().front()->ProbabilityCutoff();
            Check(mapped > previous && mapped >= 0 && mapped <= 1, "playback cutoff plateau");
            if (percent == 97) Check(std::abs(mapped - .40f) < .001, "manifest operating point");
            previous = mapped;
        }
        Check(prefs.SaveToFile(argv[2]), "save");
        auto restored = state::Preferences::LoadFromFile(argv[2]);
        Check(restored.active_wake_words == prefs.active_wake_words && restored.active_wake_types == prefs.active_wake_types,
              "reboot preserves types and order");
        for (std::size_t i = 0; i < ids.size(); ++i) {
            auto path = audio::FindWakeConfig(dir, ids[i], restored.active_wake_types->at(i));
            Check(path.parent_path().filename() == (ids[i] == "hey_jarvis" ? "microwakeword" : "openwakeword"),
                  "load matching engine after reboot");
        }
    }
    const auto custom = std::filesystem::path(argv[2]).parent_path() / "custom";
    std::filesystem::create_directories(custom);
    std::ofstream(custom / "legacy.json") << R"({"wake_word":"Legacy"})";
    std::ofstream(custom / "bad-type.json") << R"({"type":[]})";
    std::ofstream(custom / "bad-phrase.json") << R"({"wake_word":false})";
    std::ofstream(custom / "array.json") << "[]";
    std::ofstream(custom / "partial.json") << "{";
    const auto catalog = audio::ScanAvailableWakeWords(custom);
    Check(catalog.size() == 1 && catalog.front().id == "legacy", "bad manifest poisoned the catalog");
    Check(audio::FindWakeConfig(custom, "bad-type", "micro").empty(), "invalid manifest accepted during boot");
    Check(!audio::FindWakeConfig(custom, "legacy", "micro").empty(), "legacy manifest without type rejected");
    audio::WakeSelection failed;
    Check(!audio::LoadWakeSlot(failed, dir / "missing-model.json", true), "load failure");
    Check(!primary.SnapshotOpenModels().empty() && !shadow.SnapshotModels().empty(), "failed candidate disturbed active detectors");
    primary.AddModel(audio::MicroWakeWord::FromConfig(dir / "stop.json"));
    shadow.AddModel(audio::MicroWakeWord::FromConfig(dir / "stop.json"));
    audio::InstallWakeSelection({}, primary, &shadow, prefs);
    Check(primary.SnapshotModels().size() == 1 && primary.SnapshotOpenModels().empty() &&
          shadow.SnapshotModels().size() == 1 && primary.SnapshotModels()[0]->config().id == "stop" &&
          shadow.SnapshotModels()[0]->config().id == "stop", "both detectors keep only the stop word");
    Check(prefs.SaveToFile(argv[2]), "save empty");
    const auto restored = state::Preferences::LoadFromFile(argv[2]);
    Check(restored.active_wake_types && restored.active_wake_types->empty(), "explicit empty survives reboot");
    Check(!audio::ValidWakeId("stop") && !audio::ValidWakeId("../model"), "reserved IDs");
    std::cout << "PASS mixed slot order, 101 playback thresholds, invalid manifests, empty selection and reboot" << std::endl;
}
