#include <cmath>
#include <cstdlib>
#include <iostream>
#include <fstream>
#include "audio/IAudioPlayer.h"
#include "satellite/Satellite.h"
#include "state/ServerState.h"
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

class Player final : public audio::IAudioPlayer {
public:
    bool Play(const std::string&, DoneCallback) override { playing = true; return true; }
    void Stop() override { playing = false; }
    void Pause() override { playing = false; }
    void Resume() override { playing = true; }
    void SetGain(double) override {}
    audio::PlayerState State() const override {
        return playing ? audio::PlayerState::kPlaying : audio::PlayerState::kIdle;
    }
    void SetStateChangedCallback(StateChangedCallback) override {}
    bool playing = false;
};

static void TestPlaybackPriority(audio::WakeWordEngine& primary, audio::WakeWordEngine& shadow,
                                 const state::Preferences& prefs) {
    state::ServerState server;
    server.preferences = prefs;
    Player announce, music;
    bool sendspin = false;
    audio::PcmRingBuffer mic(32000);
    satellite::Satellite sat(server, mic, primary, &announce, music, {}, [&] { return sendspin; });
    sat.SetShadowWakeEngine(&shadow);
    auto check = [&](double main, double linear) {
        sat.OnLoopTick();
        Check(std::abs(primary.SnapshotModels()[0]->ProbabilityCutoff() - main) < .001 &&
              std::abs(shadow.SnapshotModels()[0]->ProbabilityCutoff() - linear) < .001,
              "wrong Stop thresholds during playback change");
    };
    music.playing = true;
    check(.88, .76);
    announce.playing = true;
    check(.91, .93);
    announce.Stop();
    check(.88, .76);
    music.Stop();
    sat.OnLoopTick();
    Check(std::abs(primary.SnapshotModels()[0]->ProbabilityCutoff() - .65) < .001, "idle restore");
    sendspin = true;
    check(.88, .76);
}

static void TestVoiceBackendMigration(const std::filesystem::path& path) {
    for (bool concurrent_edit : {false, true}) {
        std::ofstream(path) << R"({"voice_backend":"local_ha_questions","mic_noise_suppression":2})";
        auto prefs = state::Preferences::LoadFromFile(path);
        Check(prefs.voice_backend_migrated() && prefs.voice_backend == "ha", "hybrid migration");
        state::PreferencesWriter writer;
        Check(writer.Start(path, prefs), "start backend migration");
        if (concurrent_edit) std::ofstream(path) << R"({"voice_backend":"local"})";
        Check(writer.Queue(prefs, true) && writer.Stop(), "flush backend migration");
        const auto saved = state::Preferences::LoadFromFile(path);
        Check(!saved.voice_backend_migrated() && saved.voice_backend == (concurrent_edit ? "local" : "ha"),
              "backend migration lost or overwrote a newer choice");
    }
}

static void TestStartupMerge(const std::filesystem::path& path) {
    std::ofstream(path) << R"({"mic_mute":1,"speech_boost_db":6})";
    auto prefs = state::Preferences::LoadFromFile(path);
    state::PreferencesWriter writer;
    Check(writer.Start(path, prefs), "start settings writer");
    // Hardware switches and the HA client may save while models are loading.
    std::ofstream(path) << R"({"mic_mute":0,"speech_boost_db":3,"media_muted":true,"wake_word_1_sensitivity":0.72})";
    prefs.wake_word_1_sensitivity = .85;
    prefs.stop_word_sensitivity = .7;
    Check(writer.Queue(prefs, true) && writer.Stop(), "flush startup settings");
    auto saved = state::Preferences::LoadFromFile(path);
    Check(saved.wake_sensitivity_profile == "Custom" && saved.wake_word_1_sensitivity == .72,
          "startup preset replaced manual sensitivity");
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
    TestVoiceBackendMigration(argv[2]);
    TestStartupMerge(argv[2]);
    std::ofstream(argv[2]) << R"({"mic_auto_gain":31,"mic_gain":30,"ha_audio_gain_mode":"bad","ha_audio_multiplier":0,"ha_auto_gain_limit":5,"ha_command_pre_roll_ms":-10})";
    const auto defaults = state::Preferences::LoadFromFile(argv[2]);
    Check(defaults.ha_audio_gain_mode == "Standard" && defaults.ha_audio_multiplier == 1 &&
          defaults.ha_auto_gain_limit == 1.5 && !defaults.ha_command_pre_roll_ms, "unsafe gain migration");
    auto updated = defaults;
    updated.ha_audio_gain_mode = "Auto";
    updated.ha_audio_multiplier = .75;
    updated.ha_auto_gain_limit = 1.25;
    updated.ha_command_pre_roll_ms = 700;
    Check(updated.SaveFields(argv[2], updated.ChangedFields(defaults)), "persist gain mode");
    Check(state::Preferences::LoadFromFile(argv[2]).ChangedFields(updated).empty(), "gain restart");
    const std::filesystem::path models = argv[1];
    const auto dir = models / "microwakeword";
    audio::PcmRingBuffer input(1024), linear(1024);
    audio::WakeWordEngine primary(input), shadow(linear);
    state::Preferences prefs = state::Preferences::ForPath(argv[2]);
    Check(prefs.wake_sound && prefs.wake_sensitivity_profile == "Slightly sensitive", "fresh defaults");
    std::ofstream(argv[2]) << R"({"wake_word_1_sensitivity":0.74,"wake_word_2_sensitivity":0.88})";
    auto legacy = state::Preferences::LoadFromFile(argv[2]);
    Check(legacy.wake_sensitivity_profile == "Custom" && legacy.wake_sound, "legacy migration");
    auto install = [&](const char* id, state::Preferences& target) {
        audio::WakeSelection set;
        Check(audio::LoadWakeSlot(set, audio::FindWakeConfig(dir, id, "micro"), true), "profile model");
        audio::InstallWakeSelection(std::move(set), primary, &shadow, target);
    };
    install("hey_mycroft", legacy);
    Check(legacy.wake_word_1_sensitivity == .74 && legacy.wake_word_2_sensitivity == .88,
          "legacy cutoffs overwritten");
    const auto previous = legacy;
    Check(!legacy.SelectWakeProfile("invalid") && legacy.SelectWakeProfile("Very sensitive"),
          "profile validation");
    legacy.wake_sound = false;
    audio::ResolveWakeSensitivities(primary, legacy);
    Check(std::abs(*legacy.wake_word_1_sensitivity - .93) < .001, "preset over legacy");
    Check(legacy.SaveFields(argv[2], legacy.ChangedFields(previous)), "save manual backup");
    auto manual = state::Preferences::LoadFromFile(argv[2]);
    Check(!manual.wake_sound && manual.wake_sensitivity_profile == "Very sensitive" &&
          manual.SelectWakeProfile("Custom") && manual.wake_word_1_sensitivity == .74 &&
          manual.wake_word_2_sensitivity == .88, "restore manual settings after restart");
    std::ofstream(argv[2]) << "{}";
    const auto clean = prefs;
    install("hey_mycroft", prefs);
    Check(prefs.SaveFields(argv[2], prefs.ChangedFields(clean)), "save first preset");
    prefs = state::Preferences::LoadFromFile(argv[2]);
    Check(prefs.wake_sensitivity_profile == "Slightly sensitive", "restart lost preset");
    auto levels = [&](const char* id, std::array<double, 3> expected) {
        install(id, prefs);
        for (unsigned i = 0; i < 3; ++i) {
            prefs.SelectWakeProfile(prefs.kWakeProfiles[i]);
            audio::ResolveWakeSensitivities(primary, prefs);
            audio::ApplyWakeCutoffs(primary, &shadow, prefs, audio::WakeMode::kIdle);
            Check(std::abs(primary.SnapshotModels().front()->ProbabilityCutoff() - expected[i]) < .001,
                  "wrong profile cutoff");
        }
    };
    levels("hey_mycroft", {.99, .95, .93});
    levels("okay_nabu", {.85, .69, .56});
    levels("hey_jarvis", {.97, .92, .83});
    levels("alexa", {.90, .90, .90});
    prefs = clean;
    for (bool open_first : {false, true}) {
        audio::WakeSelection set;
        const auto micro = audio::FindWakeConfig(dir, "hey_jarvis", "micro");
        const auto open = audio::FindWakeConfig(dir, "hey_rhasspy", "open");
        Check(audio::LoadWakeSlot(set, open_first ? open : micro, true), "first model");
        Check(audio::LoadWakeSlot(set, open_first ? micro : open, true), "second model");
        Check(audio::LoadWakeSlot(set, micro, true) && set.ids.size() == 2, "deduplication");
        Check(!audio::LoadWakeSlot(set, audio::FindWakeConfig(dir,"okay_nabu"), true), "slot limit");
        const auto ids = set.ids;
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
        prefs.verified_wake_word_1_cutoff = .31;
        prefs.verified_wake_word_2_cutoff = .42;
        audio::ApplyWakeCutoffs(primary, &shadow, prefs, audio::WakeMode::kVerified);
        Check(std::abs(primary.SnapshotModels().front()->ProbabilityCutoff() -
                       (open_first ? .42 : .31)) < .001 &&
              std::abs(primary.SnapshotOpenModels().front()->ProbabilityCutoff() -
                       (open_first ? .31 : .42)) < .001 &&
              std::abs(shadow.SnapshotModels().front()->ProbabilityCutoff() - .4) < .001,
              "verified cutoff affected playback or the wrong slot");
        prefs.linear_playback_wake_word_1_cutoff.reset();
        prefs.linear_playback_wake_word_2_cutoff.reset();
        prefs.playback_wake_word_1_cutoff = .61;
        prefs.playback_wake_word_2_cutoff = .72;
        audio::ApplyWakeCutoffs(primary, &shadow, prefs, audio::WakeMode::kPlayback);
        const auto micro_cutoff = open_first ? .72 : .61;
        Check(std::abs(primary.SnapshotModels().front()->ProbabilityCutoff() - micro_cutoff) < .001 &&
              std::abs(shadow.SnapshotModels().front()->ProbabilityCutoff() - micro_cutoff) < .001 &&
              std::abs(primary.SnapshotOpenModels().front()->ProbabilityCutoff() -
                       (open_first ? .61 : .72)) < .001, "playback cutoff slot mismatch");
        prefs.linear_playback_wake_word_1_cutoff = .55;
        prefs.linear_playback_wake_word_2_cutoff = .56;
        prefs.tts_wake_word_1_cutoff = .81;
        prefs.tts_wake_word_2_cutoff = .82;
        prefs.linear_tts_wake_word_1_cutoff = .71;
        prefs.linear_tts_wake_word_2_cutoff = .72;
        audio::ApplyWakeCutoffs(primary, &shadow, prefs, audio::WakeMode::kAnnouncement);
        Check(std::abs(primary.SnapshotModels().front()->ProbabilityCutoff() -
                       (open_first ? .82 : .81)) < .001 &&
              std::abs(primary.SnapshotOpenModels().front()->ProbabilityCutoff() -
                       (open_first ? .81 : .82)) < .001 &&
              std::abs(shadow.SnapshotModels().front()->ProbabilityCutoff() -
                       (open_first ? .72 : .71)) < .001, "TTS cutoff slot mismatch");
        audio::ApplyWakeCutoffs(primary, &shadow, prefs, audio::WakeMode::kPlayback);
        Check(std::abs(primary.SnapshotModels().front()->ProbabilityCutoff() - micro_cutoff) < .001 &&
              std::abs(shadow.SnapshotModels().front()->ProbabilityCutoff() -
                       (open_first ? .56 : .55)) < .001, "linear music cutoff");
        audio::ApplyWakeCutoffs(primary, &shadow, prefs, audio::WakeMode::kIdle);
        Check(std::abs(primary.SnapshotModels().front()->ProbabilityCutoff() - .97) < .001 &&
              std::abs(shadow.SnapshotModels().front()->ProbabilityCutoff() - .4) < .001,
              "playback settings leaked into idle");
        Check(prefs.SaveToFile(argv[2]), "save");
        auto restored = state::Preferences::LoadFromFile(argv[2]);
        Check(restored.verified_wake_word_1_cutoff == .31 && restored.verified_wake_word_2_cutoff == .42,
              "reboot lost verified cutoffs");
        Check(restored.playback_wake_word_1_cutoff == .61 && restored.playback_wake_word_2_cutoff == .72,
              "reboot lost playback cutoffs");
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
    prefs.stop_word_sensitivity = .65;
    prefs.playback_stop_word_cutoff = .88;
    audio::ApplyWakeCutoffs(primary, &shadow, prefs, audio::WakeMode::kPlayback);
    Check(std::abs(primary.SnapshotModels()[0]->ProbabilityCutoff() - .88) < .001 &&
          std::abs(shadow.SnapshotModels()[0]->ProbabilityCutoff() - .88) < .001, "Stop playback override");
    audio::ApplyWakeCutoffs(primary, &shadow, prefs, audio::WakeMode::kVerified);
    Check(std::abs(primary.SnapshotModels()[0]->ProbabilityCutoff() - .65) < .001,
          "Stop inherited verification threshold");
    prefs.linear_playback_stop_word_cutoff = .76;
    prefs.tts_stop_word_cutoff = .91;
    prefs.linear_tts_stop_word_cutoff = .93;
    TestPlaybackPriority(primary, shadow, prefs);
    Check(prefs.SaveToFile(argv[2]), "save empty");
    const auto restored = state::Preferences::LoadFromFile(argv[2]);
    for (const auto& setting : state::kWakeCutoffs) {
        Check(restored.*setting.field == prefs.*setting.field, "lost cutoff after reboot");
        auto changed = restored;
        changed.*setting.field = std::nullopt;
        Check(changed.ChangedFields(restored).count(setting.key) == 1, "cutoff change not tracked");
    }
    Check(restored.active_wake_types && restored.active_wake_types->empty(), "explicit empty survives reboot");
    Check(!audio::ValidWakeId("stop") && !audio::ValidWakeId("../model"), "reserved IDs");
    std::cout << "PASS mixed slot order, 101 playback thresholds, invalid manifests, empty selection and reboot" << std::endl;
}
