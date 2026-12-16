#pragma once

#include <array>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <tr_afe/Frontend.h>

namespace lva::audio {

// One bounded QA recording. The ALSA thread copies complete frames into
// preallocated memory. A single worker writes the take after it is sealed.
class AfeTestCapture {
public:
    static constexpr std::size_t kChannels = 4;

    struct Settings {
        std::filesystem::path directory;
        unsigned seconds;
        std::string device;
        unsigned primary_mic;
        std::array<int, 2> ref_channels;
        std::optional<tr_afe::Config> frontend;
    };

    explicit AfeTestCapture(Settings settings);
    ~AfeTestCapture();

    AfeTestCapture(const AfeTestCapture&) = delete;
    AfeTestCapture& operator=(const AfeTestCapture&) = delete;

    void Begin();
    bool WantsFrame();
    void Append(const std::int16_t* raw, const std::int16_t* wake, const std::int16_t* speech,
                const std::int16_t* secondary, int noise_level, float wake_gain,
                float speech_gain, bool gap_before, int playback_active, int spatial_active,
                tr_afe::Diagnostics diagnostics = {});
    void Seal();

private:
    struct Frame {
        std::array<std::int16_t, kChannels * tr_afe::kFrameSamples> raw;
        tr_afe::PcmFrame wake, speech, secondary;
        int noise_level;
        float wake_gain, speech_gain;
        std::uint32_t elapsed_ms;
        bool gap_before;
        bool secondary_valid;
        int playback_active;
        int spatial_active;
        tr_afe::Diagnostics diagnostics;
    };

    void WriteTake() const;

    Settings settings_;
    std::vector<Frame> frames_;
    std::size_t count_ = 0;
    std::chrono::steady_clock::time_point started_;
    std::int64_t started_unix_ms_ = 0;
    bool sealed_ = false;  // Only the capture thread writes this until it is joined.
    std::mutex mutex_;
    std::condition_variable sealed_cv_;
    std::thread writer_;
};

}  // namespace lva::audio
