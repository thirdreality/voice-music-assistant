#pragma once

#include <filesystem>
#include <string_view>

#include <tr_afe/Frontend.h>

namespace lva::audio {

// Throws for an unreadable file or invalid calibration settings.
void LoadAfeCalibration(const std::filesystem::path& path, tr_afe::Config& config);
std::array<int, 2> ParseAfeReferences(std::string_view channels);

}  // namespace lva::audio
