#include <cmath>
#include <cstdlib>
#include <iostream>
#include "audio/WakeSelection.h"
#include "audio/WakeWordEngine.h"
#include "audio/MicroWakeWord.h"
#include "audio/OpenWakeWord.h"
#include "audio/PcmRingBuffer.h"
#include "state/Preferences.h"

using namespace lva;

static void Check(bool ok, const char* reason) {
    if (!ok) { std::cerr << reason << std::endl; std::exit(1); }
}

int main(int argc, char** argv) {
    Check(argc == 3, "supply the packaged wakeword directory and a temporary preference path");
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
        Check(std::abs(shadow.SnapshotModels().front()->ProbabilityCutoff() - .33f) < .001, "shadow threshold");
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
    std::cout << "PASS mixed slot order, thresholds, duplicate/overflow, empty selection and reboot" << std::endl;
}
