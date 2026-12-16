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
constexpr int kGainPlaybackHoldFrames = 30;
constexpr int kLinearGuardFrames = 150;

int ParseInt(std::string_view text, int min, int max) {
    int value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() || value < min || value > max) {
        throw std::invalid_argument("invalid numeric option: " + std::string(text));
    }
    return value;
}

void Usage() {
    std::cerr << "Usage: afe_pcm_replay [options] legacy|delay-sum|mvdr|auto INPUT.pcm PREFIX\n"
                 "Input: 16000 Hz S16_LE, interleaved mic0,mic1,ref0,ref1\n"
                 "Options: --mic 0|1 --ref 2,3|2|3|none --config FILE\n"
                 "         --noise 0..4 --speech-boost-db 0..12 --sendspin --player-active\n"
                 "Output: PREFIX.wake.pcm, PREFIX.speech.pcm, PREFIX.reference.pcm (mono)\n"
                 "        PREFIX.linear.pcm when linear_wake is enabled with AEC (default in auto)\n";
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
        {"speech-boost-db", required_argument, nullptr, 'g'},
        {"noise", required_argument, nullptr, 'n'},
        {"player-active", no_argument, nullptr, 'p'},
        {"sendspin", no_argument, nullptr, 's'},
        {"help", no_argument, nullptr, 'h'},
        {},
    };

    const lva::state::Preferences defaults;
    int speech_boost_db = defaults.speech_boost_db;
    int noise_level = defaults.mic_noise_suppression;
    std::array<int, 2> refs{2, 3};
    int mic = 0;
    bool sendspin = false;
    bool player_active = false;
    std::string calibration;
    int flag;
    while ((flag = getopt_long(argc, argv, "", options, nullptr)) != -1) {
        switch (flag) {
            case 'm': mic = ParseInt(optarg, 0, 1); break;
            case 'r': refs = lva::audio::ParseAfeReferences(optarg); break;
            case 'c': calibration = optarg; break;
            case 'g': speech_boost_db = ParseInt(optarg, 0, 12); break;
            case 'n': noise_level = ParseInt(optarg, 0, 4); break;
            case 'p': player_active = true; break;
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
    config.has_reference = refs[0] >= 0;
    const std::string_view mode = argv[optind];
    const bool use_legacy = mode == "legacy";
    if (!use_legacy) {
        const auto spatial = lva::audio::ParseSpatialMode(mode);
        if (!spatial) throw std::invalid_argument("invalid AFE mode");
        config = lva::audio::DefaultAfeConfig(*spatial, config.has_reference);
    }
    if (!calibration.empty()) lva::audio::LoadAfeCalibration(calibration, config);

    const std::filesystem::path input_path = argv[optind + 1];
    std::ifstream input(input_path, std::ios::binary);
    if (!input) throw std::runtime_error("could not open input PCM");
    const std::string prefix = argv[optind + 2];
    const bool export_linear = config.has_reference && config.linear_wake;
    for (const char* suffix : {".wake.pcm", ".speech.pcm", ".reference.pcm", ".linear.pcm"}) {
        if (!export_linear && std::string_view(suffix) == ".linear.pcm") continue;
        std::error_code error;
        if (std::filesystem::equivalent(input_path, prefix + suffix, error)) {
            throw std::invalid_argument("output path resolves to input PCM");
        }
    }
    std::ofstream wake(prefix + ".wake.pcm", std::ios::binary);
    std::ofstream speech(prefix + ".speech.pcm", std::ios::binary);
    std::ofstream reference(prefix + ".reference.pcm", std::ios::binary);
    std::ofstream linear;
    if (export_linear) linear.open(prefix + ".linear.pcm", std::ios::binary);
    if (!wake || !speech || !reference || (export_linear && !linear))
        throw std::runtime_error("could not open output PCM files");

    std::unique_ptr<tr_afe::Frontend> frontend;
    std::unique_ptr<lva::audio::WebRtcProcessor> legacy;
    if (use_legacy) {
        legacy = std::make_unique<lva::audio::WebRtcProcessor>(noise_level, config.has_reference);
    } else {
        frontend = std::make_unique<tr_afe::Frontend>(config);
    }

    std::array<std::int16_t, kChannels * tr_afe::kFrameSamples> frame;
    std::size_t frames = 0, playing = 0, spatial = 0, missed_deadline = 0;
    std::size_t spatial_playing = 0, mvdr = 0, echo = 0, double_talk = 0, linear_frames = 0;
    int gain_playback_hold = 0;
    int linear_guard = 0;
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
            // Use render samples to drive the AEC and approximate continuous
            // player state across brief dips between active render frames.
            const bool render_active = config.has_reference &&
                                       absolute_sum >= config.reference_gate * int(a.size());
            if (player_active || render_active) gain_playback_hold = kGainPlaybackHoldFrames;
            const bool hold_gain = gain_playback_hold > 0;
            if (gain_playback_hold > 0) --gain_playback_hold;
            legacy->SetFarEndActive((player_active || render_active) && !sendspin);
            legacy->SetExternalFarEndActive((player_active || render_active) && sendspin);
            output.reference_mic = a;
            const auto render = config.has_reference ? rtc::ArrayView<const std::int16_t>(ref)
                                                     : rtc::ArrayView<const std::int16_t>{};
            const auto tap = export_linear ? rtc::ArrayView<std::int16_t>(output.linear_wake)
                                           : rtc::ArrayView<std::int16_t>{};
            const auto processed = legacy->ProcessCapture(
                a, output.wake, render, tap, {.speech_boost_db = speech_boost_db, .render_hold = hold_gain});
            // Approximate the live 1.5 s guard in audio time during file replay.
            linear_guard = processed.linear_valid ? std::min(kLinearGuardFrames + 1, linear_guard + 1) : 0;
            output.diagnostics.linear_valid = linear_guard > kLinearGuardFrames;
            if (!output.diagnostics.linear_valid) output.linear_wake.fill(0);
            if (!processed.apm_ok) throw std::runtime_error("legacy capture processing failed");
            output.playback_active = processed.playback_active;
            output.speech = a;
        } else if (!frontend->Process(a, b, ref, noise_level, output, speech_boost_db, player_active)) {
            throw std::runtime_error("dual-mic AFE processing failed");
        }
        const auto elapsed = std::chrono::steady_clock::now() - start;
        longest = std::max(longest, std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed));
        missed_deadline += elapsed > std::chrono::milliseconds(10);
        ++frames;
        playing += output.playback_active;
        spatial += output.spatial_active;
        const auto& d = output.diagnostics;
        spatial_playing += output.playback_active && output.spatial_active;
        mvdr += d.mvdr_mix > 0.f;
        echo += d.learning == tr_afe::Learning::Echo;
        double_talk += d.learning == tr_afe::Learning::DoubleTalk;
        linear_frames += d.linear_valid;
        Write(wake, output.wake);
        Write(speech, output.speech);
        Write(reference, output.reference_mic);
        if (export_linear) Write(linear, output.linear_wake);
    }

    if (!input.eof() || input.gcount() != 0) throw std::runtime_error("input PCM ends with an incomplete frame");
    if (frames == 0) throw std::runtime_error("empty PCM input");
    std::cout << "frames=" << frames << " playback=" << playing << " spatial=" << spatial
              << " spatial_playing=" << spatial_playing << " mvdr=" << mvdr
              << " echo_updates=" << echo << " double_talk=" << double_talk
              << " linear=" << linear_frames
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
