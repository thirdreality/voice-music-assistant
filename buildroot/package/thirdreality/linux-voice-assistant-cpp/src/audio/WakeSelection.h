#pragma once

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "audio/OpenWakeWordFeatures.h"
#include "audio/WakeCutoffs.h"

namespace lva::state { class Preferences; }
namespace lva::audio {

class MicroWakeWord;
class OpenWakeWord;
class WakeWordEngine;

struct WakeSelection {
    std::vector<std::string> ids;
    std::vector<std::string> types;
    std::vector<std::shared_ptr<MicroWakeWord>> micro;
    std::vector<std::shared_ptr<MicroWakeWord>> shadow;
    std::vector<std::shared_ptr<OpenWakeWord>> open;
    std::unique_ptr<OpenWakeWordFeatures> features;
};

bool ValidWakeId(const std::string& id);
std::filesystem::path FindWakeConfig(const std::filesystem::path& preferred,
                                     const std::string& id, const std::string& type = {});
bool LoadWakeSlot(WakeSelection& selection, const std::filesystem::path& path, bool shadow);
void ResolveWakeSensitivities(WakeWordEngine& primary, state::Preferences& prefs);
void InstallWakeSelection(WakeSelection selection, WakeWordEngine& primary, WakeWordEngine* shadow,
                          state::Preferences& prefs);
enum class WakeMode { kIdle, kPlayback, kAnnouncement, kVerified };
void ApplyWakeCutoffs(WakeWordEngine& primary, WakeWordEngine* shadow,
                      const state::Preferences& prefs, const WakeCutoffs& cutoffs, WakeMode mode);
void SetWakeCutoff(const std::string& id, float value, WakeWordEngine& primary, WakeWordEngine* shadow);

}  // namespace lva::audio
