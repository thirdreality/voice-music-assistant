#include <getopt.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

#include <tr_afe/Frontend.h>

#include "audio/AfeConfig.h"
#include "audio/WebRtcProcessor.h"
#include "state/Preferences.h"

namespace {

using tr_afe::PcmFrame;
constexpr std::size_t kChannels = 4;

int ParseInt(std::string_view text, int min, int max) {
    int value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() || value < min || value > max) {
        throw std::invalid_argument("invalid numeric option: " + std::string(text));
    }
    return value;
}

void Usage() {
    std::cerr << "Usage: afe_pcm_replay [options] legacy|delay-sum|mvdr INPUT.pcm PREFIX\n"
                 "Input: 16000 Hz S16_LE, interleaved mic0,mic1,ref0,ref1\n"
                 "Options: --mic 0|1 --ref 2,3|2|3|none --config FILE\n"
                 "         --gain-db N --noise 0..4 --volume-percent N --sendspin\n"
                 "Output: PREFIX.wake.pcm, PREFIX.speech.pcm, PREFIX.reference.pcm (mono)\n";
}

void Write(std::ofstream& file, const PcmFrame& frame) {
    if (!file.write(reinterpret_cast<const char*>(frame.data()), sizeof(frame))) {
        throw std::runtime_error("could not write PCM output");
    }
}

int Run(int argc, char** argv) {
    static constexpr option options[] = {
        {"mic", required_argument, nullptr, 'm'},
        {"ref", required_argument, nullptr, 'r'},
        {"config", required_argument, nullptr, 'c'},
        {"gain-db", required_argument, nullptr, 'g'},
        {"noise", required_argument, nullptr, 'n'},
        {"volume-percent", required_argument, nullptr, 'v'},
        {"sendspin", no_argument, nullptr, 's'},
        {"help", no_argument, nullptr, 'h'},
        {},
    };

    const lva::state::Preferences defaults;
    tr_afe::SpeechLevels levels{defaults.mic_auto_gain, defaults.mic_noise_suppression, defaults.mic_volume};
    std::array<int, 2> refs{2, 3};
    int mic = 0;
    bool sendspin = false;
    std::string calibration;
    int flag;
    while ((flag = getopt_long(argc, argv, "", options, nullptr)) != -1) {
        switch (flag) {
            case 'm': mic = ParseInt(optarg, 0, 1); break;
            case 'r': refs = lva::audio::ParseAfeReferences(optarg); break;
            case 'c': calibration = optarg; break;
            case 'g': levels.gain_db = ParseInt(optarg, 0, 31); break;
            case 'n': levels.noise_level = ParseInt(optarg, 0, 4); break;
            case 'v': levels.volume_percent = ParseInt(optarg, 1, 4000); break;
            case 's': sendspin = true; break;
            case 'h': Usage(); return EXIT_SUCCESS;
            default: Usage(); return EXIT_FAILURE;
        }
    }
    if (argc - optind != 3) {
        Usage();
        return EXIT_FAILURE;
    }

    tr_afe::Config config;
    const std::string_view mode = argv[optind];
    const bool use_legacy = mode == "legacy";
    if (mode == "delay-sum") config.mode = tr_afe::SpatialMode::kDelaySum;
    else if (!use_legacy && mode != "mvdr") throw std::invalid_argument("invalid AFE mode");
    config.has_reference = refs[0] >= 0;
    if (!calibration.empty()) lva::audio::LoadAfeCalibration(calibration, config);

    const std::filesystem::path input_path = argv[optind + 1];
    std::ifstream input(input_path, std::ios::binary);
    if (!input) throw std::runtime_error("could not open input PCM");
    const std::string prefix = argv[optind + 2];
    for (const char* suffix : {".wake.pcm", ".speech.pcm", ".reference.pcm"}) {
        std::error_code error;
        if (std::filesystem::equivalent(input_path, prefix + suffix, error)) {
            throw std::invalid_argument("output path resolves to input PCM");
        }
    }
    std::ofstream wake(prefix + ".wake.pcm", std::ios::binary);
    std::ofstream speech(prefix + ".speech.pcm", std::ios::binary);
    std::ofstream reference(prefix + ".reference.pcm", std::ios::binary);
    if (!wake || !speech || !reference) throw std::runtime_error("could not open output PCM files");

    std::unique_ptr<tr_afe::Frontend> frontend;
    std::unique_ptr<lva::audio::WebRtcProcessor> legacy;
    if (use_legacy) {
        legacy = std::make_unique<lva::audio::WebRtcProcessor>(levels.gain_db, levels.noise_level,
                                                              config.has_reference);
    } else {
        frontend = std::make_unique<tr_afe::Frontend>(config);
    }

    std::array<std::int16_t, kChannels * tr_afe::kFrameSamples> frame;
    std::size_t frames = 0, playing = 0, spatial = 0, missed_deadline = 0;
    std::chrono::nanoseconds longest{0};
    while (input.read(reinterpret_cast<char*>(frame.data()), sizeof(frame))) {
        PcmFrame a, b, ref{};
        int absolute_sum = 0;
        for (std::size_t i = 0; i < a.size(); ++i) {
            const auto* row = frame.data() + i * kChannels;
            a[i] = row[mic];
            b[i] = row[1 - mic];
            if (config.has_reference) {
                ref[i] = refs[1] >= 0 ? (int(row[refs[0]]) + int(row[refs[1]])) >> 1 : row[refs[0]];
                absolute_sum += std::abs(int(ref[i]));
            }
        }

        tr_afe::Output output;
        const auto start = std::chrono::steady_clock::now();
        if (legacy) {
            // Runtime gets these gates from player state. A PCM file has only
            // the reference, so use its activity as a proxy.
            output.playback_active = config.has_reference &&
                                     absolute_sum >= config.reference_gate * int(a.size());
            legacy->SetFarEndActive(output.playback_active && !sendspin);
            legacy->SetExternalFarEndActive(output.playback_active && sendspin);
            output.reference_mic = a;
            auto reverse = ref;
            if (config.has_reference && !legacy->ProcessReverse(reverse.data(), reverse.size())) {
                throw std::runtime_error("legacy AEC render processing failed");
            }
            if (!legacy->Process(a.data(), a.size())) throw std::runtime_error("legacy capture processing failed");
            output.wake = a;
            if (config.has_reference) legacy->SuppressSendspinResidual(a.data(), ref.data(), a.size());
            const float volume = levels.volume_percent / 100.f;
            for (std::size_t i = 0; i < a.size(); ++i) {
                output.speech[i] = std::clamp(std::lround(a[i] * volume), -32768L, 32767L);
            }
        } else if (!frontend->Process(a, b, ref, levels, output)) {
            throw std::runtime_error("dual-mic AFE processing failed");
        }
        const auto elapsed = std::chrono::steady_clock::now() - start;
        longest = std::max(longest, std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed));
        missed_deadline += elapsed > std::chrono::milliseconds(10);
        ++frames;
        playing += output.playback_active;
        spatial += output.spatial_active;
        Write(wake, output.wake);
        Write(speech, output.speech);
        Write(reference, output.reference_mic);
    }

    if (!input.eof() || input.gcount() != 0) throw std::runtime_error("input PCM ends with an incomplete frame");
    if (frames == 0) throw std::runtime_error("empty PCM input");
    std::cout << "frames=" << frames << " playback=" << playing << " spatial=" << spatial
              << " max_us=" << std::chrono::duration_cast<std::chrono::microseconds>(longest).count()
              << " over_10ms=" << missed_deadline << '\n';
    return EXIT_SUCCESS;
}

}  // namespace

int main(int argc, char** argv) {
    try {
        return Run(argc, argv);
    } catch (const std::exception& error) {
        std::cerr << "afe_pcm_replay: " << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
