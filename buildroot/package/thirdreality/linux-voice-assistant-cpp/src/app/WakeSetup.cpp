#include <sstream>
#include <chrono>
#include <vector>

#include "app/Application.h"
#include "app/Signals.h"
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
}

void Application::LoadWakeModels() {
    wakeword_engine = std::make_unique<lva::audio::WakeWordEngine>(*wake_ring);

    linear_wakeword_engine = std::make_unique<lva::audio::WakeWordEngine>(*linear_wake_ring);
    auto* shadow = webrtc_processor ? linear_wakeword_engine.get() : nullptr;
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
    if (shadow) install_stop(*shadow, true);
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
            preferences_corrupt ? state.RequestPreferencesRecovery() : state.SavePreferences(true);
        if (queued) {
            LVA_LOGI(kTag, "queued complete config for %s", state.preferences_path.c_str());
        } else {
            LVA_LOGW(kTag, "failed to persist first-boot config to %s",
                     state.preferences_path.c_str());
        }
    }
}

void Application::StartWakeDetection() {
    wakeword_engine->SetDetectionCallback([this](const std::string& model_id, float prob,
                                                 std::optional<std::size_t> capture_end) {
        if (model_id == "stop") {
            LVA_LOGD("wake", "stop word detected prob=%.3f", prob);
            satellite->OnStopDetected();
            return;
        }

        const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count();

        constexpr std::int64_t kWakeDedupNs = 1'000'000'000LL;

        auto previous = last_wake_dispatch_ns.load(std::memory_order_relaxed);

        while (true) {
            if (previous != 0 && now_ns - previous < kWakeDedupNs) {
                LVA_LOGD("wake",
                         "duplicate wake suppressed source=post_apm "
                         "id=%s prob=%.3f",
                         model_id.c_str(), prob);
                return;
            }

            if (last_wake_dispatch_ns.compare_exchange_weak(
                    previous, now_ns, std::memory_order_relaxed, std::memory_order_relaxed)) {
                break;
            }
        }

        LVA_LOGD("wake",
                 "wake candidate source=post_apm "
                 "id=%s prob=%.3f",
                 model_id.c_str(), prob);

        satellite->OnWakeDetected(model_id, prob, capture_end);
    });

    linear_wakeword_engine->SetDetectionCallback([this](const std::string& model_id, float prob,
                                                 std::optional<std::size_t> capture_end) {
        const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count();

        if (model_id == "stop") {
            const auto guard_until_ns =
                webrtc_processor != nullptr ? webrtc_processor->LinearGuardUntilNs() : 0;

            if (guard_until_ns != 0 && now_ns < guard_until_ns) {
                const auto remaining_ms = (guard_until_ns - now_ns) / 1'000'000LL;

                LVA_LOGD("wake",
                         "linear stop guard suppressed "
                         "prob=%.3f remaining_ms=%lld",
                         prob, static_cast<long long>(remaining_ms));
                return;
            }

            LVA_LOGD("wake", "stop word detected source=linear_aec prob=%.3f", prob);
            satellite->OnStopDetected();
            return;
        }

        const auto guard_until_ns =
            webrtc_processor != nullptr ? webrtc_processor->LinearGuardUntilNs() : 0;

        if (guard_until_ns != 0 && now_ns < guard_until_ns) {
            const auto remaining_ms = (guard_until_ns - now_ns) / 1'000'000LL;

            LVA_LOGD("wake",
                     "linear resume guard suppressed "
                     "id=%s prob=%.3f remaining_ms=%lld",
                     model_id.c_str(), prob, static_cast<long long>(remaining_ms));

            return;
        }

        constexpr std::int64_t kWakeDedupNs = 1'000'000'000LL;

        auto previous = last_wake_dispatch_ns.load(std::memory_order_relaxed);

        while (true) {
            if (previous != 0 && now_ns - previous < kWakeDedupNs) {
                LVA_LOGD("wake",
                         "duplicate wake suppressed source=linear_aec "
                         "id=%s prob=%.3f",
                         model_id.c_str(), prob);
                return;
            }

            if (last_wake_dispatch_ns.compare_exchange_weak(
                    previous, now_ns, std::memory_order_relaxed, std::memory_order_relaxed)) {
                break;
            }
        }

        LVA_LOGD("wake",
                 "wake candidate source=linear_aec "
                 "id=%s prob=%.3f",
                 model_id.c_str(), prob);

        satellite->OnWakeDetected(model_id, prob, capture_end);
    });

    SetSignalWakeEngine(wakeword_engine.get());

    if (!wakeword_engine->Start()) {
        LVA_LOGW(kTag,
                 "wake-word engine failed to start; voice "
                 "pipeline disabled");
    }

    if (!linear_wakeword_engine->SnapshotModels().empty()) {
        if (!linear_wakeword_engine->Start()) {
            LVA_LOGW(kTag, "linear-AEC shadow wake engine failed to start");
        } else {
            LVA_LOGI(kTag,
                     "dual-path wake active "
                     "(primary=post_apm secondary=linear_aec)");

            LVA_LOGI(kTag, "wake guards active: linear_resume=1500 ms stop_after_wake=1000 ms");
        }
    }
}

}  // namespace lva::app
