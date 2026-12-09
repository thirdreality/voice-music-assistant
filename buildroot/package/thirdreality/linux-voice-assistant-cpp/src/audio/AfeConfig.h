#pragma once

#include <filesystem>
#include <string_view>

#include <tr_afe/Frontend.h>

namespace lva::audio {

// Throws for an unreadable file or invalid calibration settings.
void LoadAfeCalibration(const std::filesystem::path& path, tr_afe::Config& config);
// The dual AFE uses mics 0/1. Legacy permits alternative four-channel
// layouts, with the selected microphone excluded from the references.
std::array<int, 2> ParseAfeReferences(std::string_view channels, int legacy_mic = -1);

}  // namespace lva::audio
