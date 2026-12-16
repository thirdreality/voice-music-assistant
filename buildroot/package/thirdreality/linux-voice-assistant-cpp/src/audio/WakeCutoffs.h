#pragma once

#include <optional>

namespace lva::audio {

// Process-only overrides. Empty fields keep the automatic detector thresholds.
struct WakeCutoffs {
    struct Detector {
        std::optional<float> playback;
        std::optional<float> linear_playback;
        std::optional<float> tts;
        std::optional<float> linear_tts;
        std::optional<float> verified;
    };

    Detector wake_1;
    Detector wake_2;
    Detector stop;
};

}  // namespace lva::audio
