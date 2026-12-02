#include "audio/AfeConfig.h"

#include <fstream>
#include <stdexcept>

#include <nlohmann/json.hpp>

namespace lva::audio {

std::array<int, 2> ParseAfeReferences(std::string_view channels) {
    if (channels.empty() || channels == "none") return {-1, -1};
    const auto parse = [](std::string_view slot) {
        if (slot == "2" || slot == "3") return slot.front() - '0';
        throw std::invalid_argument("AFE reference channels must be 2, 3, 2,3 or none");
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
    config.secondary_gain_db = json.value("secondary_gain_db", config.secondary_gain_db);
    config.secondary_delay_samples = json.value("secondary_delay_samples", config.secondary_delay_samples);
    config.invert_secondary = json.value("invert_secondary", config.invert_secondary);
    config.reference_gate = json.value("reference_gate", config.reference_gate);
    config.stream_delay_ms = json.value("stream_delay_ms", config.stream_delay_ms);
    config.wake_gain_db = json.value("wake_gain_db", config.wake_gain_db);
    if (!config.Valid()) throw std::invalid_argument("AFE calibration value out of range");
}

}  // namespace lva::audio
