#include "audio/WakeSelection.h"

#include <algorithm>
#include <exception>
#include "util/Log.h"

#include "audio/MicroWakeWord.h"
#include "audio/OpenWakeWord.h"
#include "audio/WakeWordEngine.h"
#include "audio/WakeWordScanner.h"
#include "state/Preferences.h"

namespace lva::audio {

bool ValidWakeId(const std::string& id) {
    return !id.empty() && id != "stop" && id != "." && id != ".." &&
           id.find_first_of("/\\") == std::string::npos && id.find(char(0)) == std::string::npos;
}

std::filesystem::path FindWakeConfig(const std::filesystem::path& preferred,
                                     const std::string& id, const std::string& type) {
    if (!ValidWakeId(id)) return {};
    for (const auto& dir : {preferred, preferred.parent_path() / "microwakeword",
                             preferred.parent_path() / "openwakeword"}) {
        auto path = dir / (id + ".json");
        if (!std::filesystem::is_regular_file(path)) continue;
        const auto declared = ReadWakeWordType(dir, id);
        if (declared && (type.empty() || (*declared == "open" ? "open" : "micro") == type))
            return path;
    }
    return {};
}

bool LoadWakeSlot(WakeSelection& selection, const std::filesystem::path& path, bool use_shadow) try {
    const auto id = path.stem().string();
    if (!ValidWakeId(id)) return false;
    if (std::find(selection.ids.begin(), selection.ids.end(), id) != selection.ids.end()) return true;
    if (selection.ids.size() >= 2) return false;
    const auto dir = path.parent_path();
    const auto declared = ReadWakeWordType(dir, id);
    if (!declared) return false;
    const bool open = *declared == "open";
    if (open) {
        if (!selection.features) {
            auto features = std::make_unique<OpenWakeWordFeatures>();
            auto feature_dir = std::filesystem::exists(dir / "embedding_model.tflite")
                ? dir : dir.parent_path() / "openwakeword";
            if (!features->Load(feature_dir)) return false;
            selection.features = std::move(features);
        }
        auto model = OpenWakeWord::FromConfig(path);
        if (!model || !model->Ok()) return false;
        selection.open.push_back(std::move(model));
    } else {
        auto model = MicroWakeWord::FromConfig(path);
        if (!model || !model->Ok()) return false;
        model->SetSourceTag("post_apm");
        if (use_shadow) {
            auto shadow = MicroWakeWord::FromConfig(path);
            if (!shadow || !shadow->Ok()) return false;
            shadow->SetSourceTag("linear_aec");
            selection.shadow.push_back(std::move(shadow));
        }
        selection.micro.push_back(std::move(model));
    }
    selection.ids.push_back(id);
    selection.types.emplace_back(open ? "open" : "micro");
    return true;
} catch (const std::exception& error) {
    LVA_LOGW("wake", "cannot load %s: %s", path.c_str(), error.what());
    return false;
}

static void SetDetectorCutoffs(const std::string& id, float value, WakeWordEngine& primary,
                               WakeWordEngine* shadow, float normal, std::optional<double> linear,
                               float ordinary) {
    for (const auto& m : primary.SnapshotModels())
        if (m->config().id == id) m->SetProbabilityCutoff(value, ordinary);
    for (const auto& m : primary.SnapshotOpenModels())
        if (m->config().id == id) m->SetProbabilityCutoff(value, ordinary);
    if (shadow) {
        for (const auto& m : shadow->SnapshotModels()) {
            if (m->config().id != id) continue;
            if (linear) {
                m->SetProbabilityCutoff(*linear);
                continue;
            }
            // Preserve the calibrated playback cutoff at the manifest setting,
            // with a distinct cutoff for every intermediate slider position.
            constexpr float playback_default = 0.40f;
            const float base = std::clamp(m->config().probability_cutoff, 0.0f, 1.0f);
            const float setting = std::clamp(normal, 0.0f, 1.0f);
            float cutoff = playback_default;
            if (setting < base) {
                cutoff = playback_default * setting / base;
            } else if (setting > base) {
                cutoff += (1.0f - playback_default) * (setting - base) / (1.0f - base);
            }
            m->SetProbabilityCutoff(cutoff);
        }
    }
}

void SetWakeCutoff(const std::string& id, float value, WakeWordEngine& primary, WakeWordEngine* shadow) {
    SetDetectorCutoffs(id, value, primary, shadow, value, std::nullopt, value);
}

void ApplyWakeCutoffs(WakeWordEngine& primary, WakeWordEngine* shadow,
                      const state::Preferences& prefs, WakeMode mode) {
    using Setting = std::optional<double>;
    const auto apply = [&](const std::string& id, Setting normal, Setting playback,
                           Setting linear_playback, Setting tts, Setting linear_tts,
                           Setting verified = std::nullopt) {
        if (!normal) return;
        Setting main, linear;
        if (mode == WakeMode::kPlayback || mode == WakeMode::kAnnouncement) {
            main = playback;
            linear = linear_playback ? linear_playback : playback;
            if (mode == WakeMode::kAnnouncement) {
                if (tts) main = tts;
                if (linear_tts) linear = linear_tts;
                else if (tts) linear = tts;
            }
        } else if (mode == WakeMode::kVerified) {
            main = verified;  // The linear detector never uses a verification override.
        }
        const float cutoff = main.value_or(*normal);
        SetDetectorCutoffs(id, cutoff, primary, shadow, *normal, linear,
                           mode == WakeMode::kVerified ? *normal : cutoff);
    };
    const auto& ids = prefs.active_wake_words;
    if (!ids.empty() && ids[0])
        apply(*ids[0], prefs.wake_word_1_sensitivity, prefs.playback_wake_word_1_cutoff,
              prefs.linear_playback_wake_word_1_cutoff, prefs.tts_wake_word_1_cutoff,
              prefs.linear_tts_wake_word_1_cutoff, prefs.verified_wake_word_1_cutoff);
    if (ids.size() > 1 && ids[1])
        apply(*ids[1], prefs.wake_word_2_sensitivity, prefs.playback_wake_word_2_cutoff,
              prefs.linear_playback_wake_word_2_cutoff, prefs.tts_wake_word_2_cutoff,
              prefs.linear_tts_wake_word_2_cutoff, prefs.verified_wake_word_2_cutoff);
    apply("stop", prefs.stop_word_sensitivity, prefs.playback_stop_word_cutoff,
          prefs.linear_playback_stop_word_cutoff, prefs.tts_stop_word_cutoff,
          prefs.linear_tts_stop_word_cutoff);
}

// Use only the loaded model's own presets. OpenWakeWord and third-party
// manifests without presets retain their original probability cutoff.
void ResolveWakeSensitivities(WakeWordEngine& primary, state::Preferences& prefs) {
    const auto& profiles = state::Preferences::kWakeProfiles;
    const auto profile = std::find(profiles.begin(), profiles.end(), prefs.wake_sensitivity_profile);
    const auto level = static_cast<std::size_t>(profile - profiles.begin());
    const auto micro = primary.SnapshotModels();
    const auto open = primary.SnapshotOpenModels();
    const auto& ids = prefs.active_wake_words;
    for (std::size_t i = 0; i < 2; ++i) {
        auto& cutoff = i == 0 ? prefs.wake_word_1_sensitivity : prefs.wake_word_2_sensitivity;
        if (prefs.wake_sensitivity_profile == "Custom" && cutoff) continue;
        cutoff.reset();
        if (i >= ids.size() || !ids[i]) continue;
        for (const auto& model : micro) {
            const auto& cfg = model->config();
            if (cfg.id != *ids[i]) continue;
            cutoff = cfg.sensitivity_cutoffs && level < cfg.sensitivity_cutoffs->size()
                         ? (*cfg.sensitivity_cutoffs)[level] : cfg.probability_cutoff;
        }
        for (const auto& model : open)
            if (model->config().id == *ids[i]) cutoff = model->config().probability_cutoff;
    }
}

// Both detector workers are stopped by the caller across replacement.
void InstallWakeSelection(WakeSelection selection, WakeWordEngine& primary, WakeWordEngine* shadow,
                          state::Preferences& prefs) {
    primary.SetActiveModels(std::move(selection.micro));
    primary.SetActiveOpenModels(std::move(selection.open));
    primary.SetOpenFeatures(std::move(selection.features));
    if (shadow) shadow->SetActiveModels(std::move(selection.shadow));
    prefs.active_wake_words.assign(selection.ids.begin(), selection.ids.end());
    prefs.active_wake_types = std::move(selection.types);
    ResolveWakeSensitivities(primary, prefs);
    ApplyWakeCutoffs(primary, shadow, prefs, WakeMode::kIdle);
}

}  // namespace lva::audio
