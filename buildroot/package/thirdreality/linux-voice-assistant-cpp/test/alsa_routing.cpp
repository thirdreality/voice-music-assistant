#include <array>
#include <stdexcept>
#include <string_view>

#include "audio/AfeConfig.h"
#include "audio/AudioCapture.h"
#include "audio/PcmRingBuffer.h"

using namespace lva::audio;

int main() {
    const auto check = [](bool ok, const char* why) {
        if (!ok) throw std::runtime_error(why);
    };
    check(ParseAfeReferences("2,3") == std::array<int, 2>{2, 3}, "dual-mic refs");
    check(ParseAfeReferences("none", 0) == std::array<int, 2>{-1, -1}, "disabled references");
    check(ParseAfeReferences("0, 1", 3) == std::array<int, 2>{0, 1}, "alternate legacy layout");
    check(ParseAfeReferences("3", 1) == std::array<int, 2>{3, -1}, "single legacy reference");
    const auto invalid = [&](std::string_view text, int mic) {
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
    PcmRingBuffer ring(16000);
    AudioCapture::Options config;
    config.backend = AudioCapture::Backend::kAlsa;
    for (const std::array<int, 2> refs : {std::array<int, 2>{4, 2}, {-1, 3}, {1, 1}, {0, -1}}) {
        config.ref_channels = refs;
        AudioCapture capture(config, ring);
        check(!capture.Start(), "invalid direct capture routing reached driver");
    }
    config.ref_channels = {-1, -1};
    config.mic_channel = config.alsa_channels;
    AudioCapture capture(config, ring);
    check(!capture.Start(), "invalid direct mic routing reached driver");
}
