#include <chrono>
#include <sstream>
#include <vector>

#include "app/Application.h"
#include "app/Signals.h"
#include "audio/AudioCapture.h"
#include "audio/MicroWakeWord.h"
#include "audio/OpenWakeWord.h"
#include "audio/OpenWakeWordFeatures.h"
#include "audio/PcmRingBuffer.h"
#include "audio/WakeWordEngine.h"
#include "audio/WakeSelection.h"
#include "audio/WebRtcProcessor.h"
#include "satellite/Satellite.h"
#include "util/Log.h"

namespace lva::app {
namespace {
constexpr const char* kTag = "main";
constexpr std::int64_t kWakeDedupNs = 1'000'000'000LL;
}

void Application::LoadWakeModels() {
    wakeword_engine = std::make_unique<lva::audio::WakeWordEngine>(*wake_ring);

    linear_wakeword_engine = std::make_unique<lva::audio::WakeWordEngine>(
        *linear_wake_ring, lva::audio::WakeWordEngine::Source::kLinearAec);
    auto* shadow = audio_capture->SupportsLinearWake() ? linear_wakeword_engine.get() : nullptr;
    auto& prefs = state.preferences;
    const auto previous = prefs;
    std::vector<std::string> ids;
    for (const auto& id : prefs.active_wake_words) {
        if (id && !id->empty()) ids.push_back(*id);
    }
    if (ids.empty() && !prefs.active_wake_types) {
        std::istringstream list(cli.wakeword_models);
        for (std::string id; std::getline(list, id, ',');) {
            const auto start = id.find_first_not_of(" \t");
            if (start != std::string::npos)
                ids.push_back(id.substr(start, id.find_last_not_of(" \t") - start + 1));
        }
    }
    const auto stop_path = wakeword_dir.parent_path() / "microwakeword" / "stop.json";
    auto install_stop = [&](auto& engine, bool linear) {
        auto stop = lva::audio::MicroWakeWord::FromConfig(stop_path);
        if (!stop || !stop->Ok()) return;
        if (!prefs.stop_word_sensitivity) prefs.stop_word_sensitivity = stop->ProbabilityCutoff();
        stop->SetSourceTag(linear ? "linear_aec" : "post_apm");
        engine.AddModel(std::move(stop));
    };
    install_stop(*wakeword_engine, false);
    // The dual-mic linear tap is for wake only.
    if (shadow && webrtc_processor) install_stop(*shadow, true);
    if (prefs.stop_word_sensitivity)
        lva::audio::SetWakeCutoff("stop", *prefs.stop_word_sensitivity, *wakeword_engine, shadow);

    lva::audio::WakeSelection selection;
    bool valid = true;
    for (std::size_t i = 0; i < ids.size(); ++i) {
        const auto type = prefs.active_wake_types && i < prefs.active_wake_types->size()
            ? (*prefs.active_wake_types)[i] : std::string{};
        const auto path = lva::audio::FindWakeConfig(wakeword_dir, ids[i], type);
        if (path.empty() || !lva::audio::LoadWakeSlot(selection, path, shadow != nullptr)) {
            LVA_LOGW(kTag, "failed to restore wake word '%s'", ids[i].c_str());
            valid = false;
            break;
        }
    }
    if (valid) lva::audio::InstallWakeSelection(std::move(selection), *wakeword_engine, shadow, prefs);
    if (!prefs.continue_conversation_delay) prefs.continue_conversation_delay = cli.continue_conversation_delay;
    prefs_dirty |= !prefs.ChangedFields(previous).empty();

    if (prefs_dirty) {
        const bool queued =
            preferences_corrupt ? state.RequestPreferencesRecovery() : state.SaveStartupDefaults();
        if (queued) {
            LVA_LOGD(kTag, "queued startup settings for %s", state.preferences_path.c_str());
        } else {
            LVA_LOGW(kTag, "failed to persist first-boot config to %s",
                     state.preferences_path.c_str());
        }
    }
}

void Application::StartWakeDetection() {
    using Source = lva::audio::WakeWordEngine::Source;
    const auto on_detected = [this](Source source, const std::string& model_id, float prob,
                                    std::optional<std::size_t> capture_end, bool requires_verification) {
        const bool linear = source == Source::kLinearAec;
        const char* source_tag = linear ? "linear_aec" : "post_apm";
        const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch()).count();

        // Only the linear tap needs time to converge, including for stop words.
        if (linear && webrtc_processor) {
            const auto guard_until_ns = webrtc_processor->LinearGuardUntilNs();
            if (now_ns < guard_until_ns) {
                LVA_LOGD("wake", "linear guard suppressed id=%s prob=%.3f remaining_ms=%lld",
                         model_id.c_str(), prob, (guard_until_ns - now_ns) / 1'000'000LL);
                return;
            }
        }
        if (model_id == "stop") {
            LVA_LOGD("wake", "stop word detected source=%s prob=%.3f", source_tag, prob);
            satellite->OnStopDetected();
            return;
        }

        // An unaligned weak candidate must not suppress an ordinary hit.
        if (requires_verification && !capture_end) return;

        // Both detectors can report the same utterance on different threads.
        auto previous = last_wake_dispatch_ns.load(std::memory_order_relaxed);
        do {
            if (previous != 0 && now_ns - previous < kWakeDedupNs) {
                LVA_LOGD("wake", "duplicate wake suppressed source=%s id=%s prob=%.3f",
                         source_tag, model_id.c_str(), prob);
                return;
            }
        } while (!last_wake_dispatch_ns.compare_exchange_weak(
            previous, now_ns, std::memory_order_relaxed));

        LVA_LOGD("wake", "wake candidate source=%s id=%s prob=%.3f",
                 source_tag, model_id.c_str(), prob);
        satellite->OnWakeDetected(model_id, prob, capture_end, requires_verification);
    };

    wakeword_engine->SetDetectionCallback(on_detected);
    linear_wakeword_engine->SetDetectionCallback(on_detected);
    SetSignalWakeEngine(wakeword_engine.get());

    if (!wakeword_engine->Start()) {
        LVA_LOGW(kTag, "wake-word engine failed to start; voice pipeline disabled");
    }

    if (!linear_wakeword_engine->SnapshotModels().empty()) {
        if (!linear_wakeword_engine->Start()) {
            LVA_LOGW(kTag, "linear-AEC shadow wake engine failed to start");
        } else {
            LVA_LOGD(kTag, "dual-path wake active (primary=post_apm secondary=linear_aec)");
        }
    }
}

}  // namespace lva::app
