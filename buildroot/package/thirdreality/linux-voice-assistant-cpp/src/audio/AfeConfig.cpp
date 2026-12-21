#include "audio/AfeConfig.h"

#include <fstream>
#include <stdexcept>

#include <nlohmann/json.hpp>

namespace lva::audio {
namespace {

constexpr struct {
    const char* name;
    tr_afe::SpatialMode mode;
} kSpatialModes[] = {
    {"delay-sum", tr_afe::SpatialMode::kDelaySum},
    {"mvdr", tr_afe::SpatialMode::kMvdr},
    {"auto", tr_afe::SpatialMode::kAuto},
};

}  // namespace

std::optional<tr_afe::SpatialMode> ParseSpatialMode(std::string_view name) {
    for (const auto& entry : kSpatialModes) {
        if (entry.name == name) return entry.mode;
    }
    return std::nullopt;
}

const char* SpatialModeName(tr_afe::SpatialMode mode) {
    for (const auto& entry : kSpatialModes) {
        if (entry.mode == mode) return entry.name;
    }
    throw std::invalid_argument("invalid spatial mode");
}

tr_afe::Config DefaultAfeConfig(tr_afe::SpatialMode mode, bool has_reference) {
    tr_afe::Config config;
    config.mode = mode;
    config.has_reference = has_reference;
    config.linear_wake = mode == tr_afe::SpatialMode::kAuto && has_reference;
    return config;
}

std::array<int, 2> ParseAfeReferences(std::string_view channels, int legacy_mic) {
    if (legacy_mic < -1 || legacy_mic > 3) throw std::invalid_argument("ALSA mic channel must be 0..3");
    if (channels.empty() || channels == "none") return {-1, -1};
    const auto parse = [legacy_mic](std::string_view slot) {
        const auto first = slot.find_first_not_of(" \t");
        slot = first == slot.npos ? std::string_view{} :
            slot.substr(first, slot.find_last_not_of(" \t") - first + 1);
        if (slot.size() != 1 || slot.front() < '0' || slot.front() > '3')
            throw std::invalid_argument("ALSA reference channels must be one or two indices in 0..3, or none");
        const int channel = slot.front() - '0';
        if (legacy_mic < 0 && channel < 2)
            throw std::invalid_argument("dual-mic AFE reference channels must be 2 or 3");
        if (channel == legacy_mic)
            throw std::invalid_argument("ALSA microphone and reference channels must be distinct");
        return channel;
    };
    const auto comma = channels.find(',');
    const int first = parse(channels.substr(0, comma));
    const int second = comma == channels.npos ? -1 : parse(channels.substr(comma + 1));
    if (first == second) throw std::invalid_argument("AFE reference channels must be distinct");
    return {first, second};
}

void LoadAfeCalibration(const std::filesystem::path& path, tr_afe::Config& config) {
    std::ifstream file(path);
    if (!file) throw std::runtime_error("could not open AFE calibration " + path.string());
    const auto json = nlohmann::json::parse(file);
    config.capture_gain_db = json.value("capture_gain_db", config.capture_gain_db);
    config.secondary_gain_db = json.value("secondary_gain_db", config.secondary_gain_db);
    config.secondary_delay_samples = json.value("secondary_delay_samples", config.secondary_delay_samples);
    config.invert_secondary = json.value("invert_secondary", config.invert_secondary);
    config.reference_gate = json.value("reference_gate", config.reference_gate);
    config.stream_delay_ms = json.value("stream_delay_ms", config.stream_delay_ms);
    config.continuous_reference = json.value("continuous_reference", config.continuous_reference);
    config.linear_wake = json.value("linear_wake", config.linear_wake);
    if (!config.Valid()) throw std::invalid_argument("AFE calibration value out of range");
}

}  // namespace lva::audio
