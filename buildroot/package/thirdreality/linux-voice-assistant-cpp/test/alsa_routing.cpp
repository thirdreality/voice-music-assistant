#include <getopt.h>

#include <array>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "app/CliOptions.h"
#include "audio/AfeConfig.h"
#include "audio/AudioCapture.h"
#include "audio/PcmRingBuffer.h"

namespace {
using namespace lva::audio;

void Check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

std::string CaptureMode(std::vector<std::string> args) {
    std::vector<char*> argv;
    for (auto& arg : args) argv.push_back(arg.data());
    argv.push_back(nullptr);
    optind = 0;  // Each case starts a new getopt session.
    lva::app::CliOptions cli;
    if (!lva::app::ParseCli(static_cast<int>(args.size()), argv.data(), cli)) return {};
    return cli.capture_afe;
}

void TestCaptureMode() {
    Check(CaptureMode({"lva"}) == "auto", "default dual-mic AFE");
    Check(CaptureMode({"lva", "--capture-afe", "legacy"}) == "legacy", "manual rollback");
    Check(CaptureMode({"lva", "--capture-backend", "pulse"}) == "legacy", "PulseAudio fallback");
    Check(CaptureMode({"lva", "--capture-mic-channel", "3", "--capture-ref-channels", "0,1"}) == "legacy",
          "older ALSA channel mapping");
    Check(CaptureMode({"lva", "--capture-ref-channels", "1"}) == "legacy", "alternate loopback");
    Check(CaptureMode({"lva", "--capture-afe", "auto", "--capture-backend", "pulse"}).empty(),
          "explicit dual-mic mode accepted with PulseAudio");
    Check(CaptureMode({"lva", "--capture-backend", "pulse", "--capture-afe", "auto"}).empty(),
          "argument order changed explicit AFE");
}

void TestReferenceMapping() {
    Check(ParseAfeReferences("2, 3") == std::array<int, 2>{2, 3}, "spaced dual-mic refs");
    Check(ParseAfeReferences("2,3") == std::array<int, 2>{2, 3}, "dual-mic refs");
    Check(ParseAfeReferences("none", 0) == std::array<int, 2>{-1, -1}, "disabled references");
    Check(ParseAfeReferences("0, 1", 3) == std::array<int, 2>{0, 1}, "alternate legacy layout");
    Check(ParseAfeReferences("3", 1) == std::array<int, 2>{3, -1}, "single legacy reference");
    const auto invalid = [](std::string_view text, int mic) {
        try {
            ParseAfeReferences(text, mic);
        } catch (const std::invalid_argument&) {
            return;
        }
        throw std::runtime_error("invalid ALSA flags accepted");
    };
    for (auto value : {"4", "-2", "1x", "2,", ",3", "2,3,1", "3,3", "0,2"})
        invalid(value, 0);
    invalid("0,3", -1);
    invalid("none", 8);
}

void TestLinearWake() {
    PcmRingBuffer ring(16000);
    AudioCapture::Options config;
    config.backend = AudioCapture::Backend::kAlsa;
    using tr_afe::SpatialMode;
    Check(AudioCapture(config, ring).SupportsLinearWake(), "legacy playback wake");
    config.afe = DefaultAfeConfig(SpatialMode::kAuto, true);
    Check(AudioCapture(config, ring).SupportsLinearWake(), "Auto linear wake default");
    config.afe->linear_wake = false;
    Check(!AudioCapture(config, ring).SupportsLinearWake(), "linear wake opt-out");
    Check(!DefaultAfeConfig(SpatialMode::kAuto, false).linear_wake, "no loopback");
    for (auto spatial : {SpatialMode::kDelaySum, SpatialMode::kMvdr})
        Check(!DefaultAfeConfig(spatial, true).linear_wake, "other spatial defaults changed");
    config.afe = DefaultAfeConfig(SpatialMode::kAuto, true);
    config.ref_channels = {-1, -1};
    Check(!AudioCapture(config, ring).SupportsLinearWake(), "linear wake without loopback");
    config.ref_channels = {2, 3};
    config.backend = AudioCapture::Backend::kPulse;
    Check(!AudioCapture(config, ring).SupportsLinearWake(), "linear wake on PulseAudio");
}

void TestInvalidCaptureRouting() {
    PcmRingBuffer ring(16000);
    AudioCapture::Options config;
    config.backend = AudioCapture::Backend::kAlsa;
    for (const std::array<int, 2> refs : {std::array<int, 2>{4, 2}, {-1, 3}, {1, 1}, {0, -1}}) {
        config.ref_channels = refs;
        AudioCapture capture(config, ring);
        Check(!capture.Start(), "invalid direct capture routing reached driver");
    }
    config.ref_channels = {-1, -1};
    config.mic_channel = config.alsa_channels;
    AudioCapture capture(config, ring);
    Check(!capture.Start(), "invalid direct mic routing reached driver");
}
}  // namespace

int main() {
    TestCaptureMode();
    TestReferenceMapping();
    TestLinearWake();
    TestInvalidCaptureRouting();
}
