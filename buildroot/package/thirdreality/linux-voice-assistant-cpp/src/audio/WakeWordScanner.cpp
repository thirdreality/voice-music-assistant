#include "audio/WakeWordScanner.h"

#include <fstream>
#include <nlohmann/json.hpp>

namespace lva::audio {
namespace {
// Older microWakeWord manifests omit the engine type and display phrase.
bool ReadManifest(const std::filesystem::path& file, nlohmann::json& manifest) {
    std::ifstream input(file);
    if (!input) return false;
    manifest = nlohmann::json::parse(input, nullptr, false);
    if (!manifest.is_object()) return false;
    for (const char* key : {"type", "wake_word"}) {
        const auto it = manifest.find(key);
        if (it != manifest.end() && !it->is_string()) return false;
    }
    return true;
}
}  // namespace

std::vector<WakeWordInfo> ScanAvailableWakeWords(
    const std::filesystem::path& dir) {
    std::vector<WakeWordInfo> result;
    namespace fs = std::filesystem;
    if (!fs::is_directory(dir)) return result;

    for (const auto& entry : fs::directory_iterator(dir)) {
        if (entry.path().extension() != ".json") continue;
        nlohmann::json j;
        if (!ReadManifest(entry.path(), j)) continue;

        WakeWordInfo info;
        info.id = entry.path().stem().string();
        if (info.id == "stop") continue;  // exclude stop model
        info.wake_word = j.value("wake_word", info.id);
        info.type = j.value("type", "");
        if (j.contains("trained_languages") &&
            j["trained_languages"].is_array()) {
            for (const auto& lang : j["trained_languages"]) {
                if (lang.is_string())
                    info.trained_languages.push_back(lang.get<std::string>());
            }
        }
        result.push_back(std::move(info));
    }
    return result;
}

std::optional<std::string> ReadWakeWordType(const std::filesystem::path& dir,
                                            const std::string& id) {
    nlohmann::json j;
    if (!ReadManifest(dir / (id + ".json"), j)) return std::nullopt;
    return j.value("type", "");
}

}  // namespace lva::audio
