#pragma once

#include <filesystem>
#include <optional>
#include <string_view>

#include <tr_afe/Frontend.h>

namespace lva::audio {

// Legacy uses the single-mic processor and has no spatial mode.
std::optional<tr_afe::SpatialMode> ParseSpatialMode(std::string_view name);
const char* SpatialModeName(tr_afe::SpatialMode mode);

// Shared by live ALSA capture and offline replay, before calibration overrides.
tr_afe::Config DefaultAfeConfig(tr_afe::SpatialMode mode, bool has_reference);

// Throws for an unreadable file or invalid calibration settings.
void LoadAfeCalibration(const std::filesystem::path& path, tr_afe::Config& config);
// The dual AFE uses mics 0/1. Legacy permits alternative four-channel
// layouts, with the selected microphone excluded from the references.
std::array<int, 2> ParseAfeReferences(std::string_view channels, int legacy_mic = -1);

}  // namespace lva::audio
