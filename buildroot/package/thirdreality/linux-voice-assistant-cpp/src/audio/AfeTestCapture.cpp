#include "audio/AfeTestCapture.h"

#include <algorithm>
#include <cerrno>
#include <fstream>
#include <stdexcept>
#include <system_error>

#include <sys/stat.h>

#include <nlohmann/json.hpp>

#include "audio/AfeConfig.h"
#include "util/Log.h"

namespace lva::audio {
namespace {

constexpr const char* kTag = "afe-test";
constexpr std::size_t kFramesPerSecond = tr_afe::kSampleRate / tr_afe::kFrameSamples;

const char* LearningName(tr_afe::Learning learning) {
    using tr_afe::Learning;
    switch (learning) {
        case Learning::Target: return "target";
        case Learning::Playback: return "playback_hold";
        case Learning::Echo: return "echo_only";
        case Learning::DoubleTalk: return "near_end_guard";
        case Learning::BadPair: return "bad_pair";
        case Learning::Fixed: return "fixed";
    }
    return "unknown";
}

template <typename Array>
void WritePcm(std::ofstream& file, const Array& samples) {
    file.write(reinterpret_cast<const char*>(samples.data()), samples.size() * sizeof(samples[0]));
}

}  // namespace

AfeTestCapture::AfeTestCapture(Settings settings) : settings_(std::move(settings)) {
    if (settings_.seconds < 1 || settings_.seconds > 60) {
        throw std::invalid_argument("AFE QA capture must be 1 to 60 seconds");
    }
    frames_.resize(settings_.seconds * kFramesPerSecond);
    if (::mkdir(settings_.directory.c_str(), 0700) != 0) {
        throw std::system_error(errno, std::generic_category(),
                                "create new AFE take directory " + settings_.directory.string());
    }
    writer_ = std::thread([this] {
        {
            std::unique_lock<std::mutex> lock(mutex_);
            sealed_cv_.wait(lock, [this] { return sealed_; });
        }
        try {
            WriteTake();
            LVA_LOGI(kTag, "take saved: %s (%zu frames)", settings_.directory.c_str(), count_);
        } catch (const std::exception& error) {
            LVA_LOGE(kTag, "could not save take %s: %s", settings_.directory.c_str(), error.what());
        }
        std::vector<Frame>().swap(frames_);
    });
}

AfeTestCapture::~AfeTestCapture() {
    Seal();
    writer_.join();
}

void AfeTestCapture::Begin() {
    started_ = std::chrono::steady_clock::now();
    started_unix_ms_ = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    LVA_LOGI(kTag, "recording %u s into %s", settings_.seconds, settings_.directory.c_str());
}

bool AfeTestCapture::WantsFrame() {
    if (sealed_) return false;
    if (count_ == frames_.size() ||
        std::chrono::steady_clock::now() - started_ >= std::chrono::seconds(settings_.seconds)) {
        Seal();
        return false;
    }
    return true;
}

void AfeTestCapture::Append(const std::int16_t* raw, const std::int16_t* wake,
                           const std::int16_t* speech, const std::int16_t* secondary,
                           int noise_level, float wake_gain, float speech_gain,
                           bool gap_before, int playback_active, int spatial_active,
                           tr_afe::Diagnostics diagnostics) {
    if (!WantsFrame()) return;

    auto& frame = frames_[count_++];
    std::copy_n(raw, frame.raw.size(), frame.raw.begin());
    std::copy_n(wake, frame.wake.size(), frame.wake.begin());
    std::copy_n(speech, frame.speech.size(), frame.speech.begin());
    frame.secondary_valid = secondary != nullptr;
    if (secondary) std::copy_n(secondary, frame.secondary.size(), frame.secondary.begin());
    else frame.secondary.fill(0);
    frame.gap_before = gap_before;
    frame.playback_active = playback_active;
    frame.spatial_active = spatial_active;
    frame.diagnostics = diagnostics;
    frame.noise_level = noise_level;
    frame.wake_gain = wake_gain;
    frame.speech_gain = speech_gain;
    frame.elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started_).count();

    if (count_ == frames_.size()) Seal();
}

void AfeTestCapture::Seal() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (sealed_) return;
        sealed_ = true;
    }
    sealed_cv_.notify_one();
}

void AfeTestCapture::WriteTake() const {
    const auto open = [this](const char* name) {
        std::ofstream file;
        file.exceptions(std::ios::badbit | std::ios::failbit);
        file.open(settings_.directory / name, std::ios::binary);
        return file;
    };
    auto raw = open("raw.pcm");
    auto wake = open("wake.pcm");
    auto speech = open("speech.pcm");
    auto secondary = open("secondary.pcm");
    auto timeline = open("frames.csv");
    timeline << "frame,elapsed_ms,gap_before,playback_active,spatial_active,secondary_valid,"
                "noise_level,wake_gain,speech_gain,primary_ok,secondary_ok,render_active,weights_ready,"
                "warmup_frames,sum_mix,mvdr_mix,learning,erle_db,linear_valid,player_active\n";
    for (std::size_t i = 0; i < count_; ++i) {
        const auto& frame = frames_[i];
        WritePcm(raw, frame.raw);
        WritePcm(wake, frame.wake);
        WritePcm(speech, frame.speech);
        WritePcm(secondary, frame.secondary);
        const auto& d = frame.diagnostics;
        timeline << i << ',' << frame.elapsed_ms << ',' << frame.gap_before << ','
                 << frame.playback_active << ',' << frame.spatial_active << ','
                 << frame.secondary_valid << ',' << frame.noise_level << ','
                 << frame.wake_gain << ',' << frame.speech_gain;
        if (settings_.frontend) {
            timeline << ',' << d.primary_ok << ',' << d.secondary_ok << ',' << d.render_active
                     << ',' << d.weights_ready << ',' << d.warmup_frames << ',' << d.sum_mix
                     << ',' << d.mvdr_mix << ',' << LearningName(d.learning)
                     << ',' << d.erle_db << ',' << d.linear_valid << ',' << d.player_active;
        } else {
            timeline << ",,,,,,,,,,,";
        }
        timeline << '\n';
    }
    raw.close();
    wake.close();
    speech.close();
    secondary.close();
    timeline.close();

    const auto& frontend = settings_.frontend;
    nlohmann::json manifest = {
        {"schema", 2},
        {"gain_control", "automatic"},
        {"mode", frontend ? SpatialModeName(frontend->mode) : "legacy"},
        {"device", settings_.device},
        {"format", "S16_LE"},
        {"sample_rate", tr_afe::kSampleRate},
        {"samples_per_frame", tr_afe::kFrameSamples},
        {"raw_channels", kChannels},
        {"primary_mic", settings_.primary_mic},
        {"reference_channels", settings_.ref_channels},
        {"started_unix_ms", started_unix_ms_},
        {"requested_seconds", settings_.seconds},
        {"captured_frames", count_},
        {"secondary_pcm", frontend ? "aligned reference microphone" : "linear AEC wake tap"},
    };
    if (frontend) {
        manifest["calibration"] = {
            {"secondary_gain_db", frontend->secondary_gain_db},
            {"secondary_delay_samples", frontend->secondary_delay_samples},
            {"invert_secondary", frontend->invert_secondary},
            {"continuous_reference", frontend->continuous_reference},
            {"linear_wake", frontend->linear_wake},
            {"reference_gate", frontend->reference_gate},
            {"stream_delay_ms", frontend->stream_delay_ms},
        };
    }
    auto file = open("manifest.json.tmp");
    file << manifest.dump(2) << '\n';
    file.close();
    std::filesystem::rename(settings_.directory / "manifest.json.tmp", settings_.directory / "manifest.json");
}

}  // namespace lva::audio
