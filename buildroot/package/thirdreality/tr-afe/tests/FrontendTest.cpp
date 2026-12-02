#include "tr_afe/Frontend.h"

#include <cmath>
#include <cstdlib>
#include <iostream>
#include <random>
#include <stdexcept>

namespace {
using namespace tr_afe;

void Check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

double Energy(const PcmFrame& frame) {
    double energy = 0;
    for (const auto sample : frame) energy += double(sample) * sample;
    return energy;
}

void TestDelaySumAndReset() {
    Config config;
    config.mode = SpatialMode::kDelaySum;
    config.has_reference = false;
    Frontend afe(config);
    Output output;
    PcmFrame primary{}, secondary{}, silence{};
    SpeechLevels levels{20, 0, 1600};
    for (unsigned i = 0; i < primary.size(); ++i) {
        primary[i] = std::lround(4000 * std::sin(0.2 * i));
        secondary[i] = primary[i];
    }

    for (int i = 0; i < 8; ++i) Check(afe.Process(primary, secondary, silence, levels, output), "delay-sum frame");
    Check(output.spatial_active && output.wake == output.reference_mic, "identical microphone sum");
    for (const auto sample : output.speech) Check(std::abs(int(sample)) <= 31130, "output peak limiter");

    for (int i = 0; i < 8; ++i) Check(afe.Process(primary, silence, silence, levels, output), "missing secondary frame");
    Check(!output.spatial_active && output.wake == output.reference_mic, "secondary failure fallback");
    for (int i = 0; i < 8; ++i) Check(afe.Process(silence, secondary, silence, levels, output), "missing primary frame");
    Check(!output.spatial_active && Energy(output.wake) > 0.5 * Energy(secondary), "primary failure fallback");

    Check(afe.Reset(), "reset");
    Check(afe.Process(silence, silence, silence, levels, output), "zero input after reset");
    Check(output.wake == silence && output.speech == silence, "reset leaked old capture");
}

void TestMvdrAndPlaybackHold() {
    Config config;
    Frontend afe(config);
    PcmFrame a{}, b{}, render{};
    Output output;
    std::minstd_rand rng(147);
    double a_history = 0, b_history = 0;
    int spatial_frames = 0;

    for (int frame = 0; frame < 260; ++frame) {
        for (unsigned i = 0; i < a.size(); ++i) {
            const double target = frame >= 165 ? (int(rng() % 2801) - 1400) : 0;
            const double noise = int(rng() % 601) - 300;
            a[i] = target + noise;
            b[i] = a_history - b_history;
            a_history = target;
            b_history = noise;
        }
        Check(afe.Process(a, b, render, {}, output), "MVDR frame");
        spatial_frames += output.spatial_active;
    }
    Check(spatial_frames > 10 && output.spatial_active, "MVDR did not learn the synthetic target");
    Check(output.wake != output.reference_mic, "MVDR did not use the second microphone");

    for (int frame = 0; frame < 320; ++frame) {
        for (unsigned i = 0; i < a.size(); ++i) render[i] = int(rng() % 2201) - 1100;
        Check(afe.Process(a, b, render, {}, output), "duplex AEC frame");
        Check(output.playback_active && output.spatial_active, "playback changed the beamformer selection");
    }
    render.fill(0);
    for (int frame = 1; frame <= 31; ++frame) {
        Check(afe.Process(a, b, render, {}, output), "playback hold frame");
        Check(output.playback_active == (frame <= 30), "playback hold length");
    }
    Check(afe.Reset(), "AEC reset");
    Check(afe.Process(render, render, render, {}, output), "AEC frame after reset");
    Check(!output.playback_active && output.wake == render, "AEC reset leaked old capture");
}

void TestAecDryAlignment() {
    Config config;
    config.mode = SpatialMode::kDelaySum;
    Frontend afe(config);
    Output output;
    PcmFrame mic{}, silence{};
    mic[0] = 4000;
    Check(afe.Process(mic, mic, silence, {}, output), "impulse frame");
    for (int i = 0; i < 2; ++i) {
        Check(output.wake == silence && output.speech == silence, "unexpected impulse delay");
        Check(afe.Process(silence, silence, silence, {}, output), "silence after impulse");
    }
    constexpr int delay = 128;
    for (int i = 0; i < delay; ++i) {
        Check(output.wake[i] == 0 && output.speech[i] == 0, "dry and wet are misaligned");
    }
    Check(output.wake[delay] > 3000 && output.speech[delay] > 3000, "AEC framing changed the alignment");
}

void TestEchoRejection() {
    Config config;
    config.mode = SpatialMode::kDelaySum;
    Frontend afe(config);
    Output output;
    std::minstd_rand rng(39);
    std::array<std::int16_t, 45> acoustic_path{};
    std::size_t pos = 0;
    double input_energy = 0, output_energy = 0;
    PcmFrame mic{}, render{};
    for (int frame = 0; frame < 700; ++frame) {
        for (unsigned i = 0; i < render.size(); ++i) {
            render[i] = int(rng() % 16001) - 8000;
            mic[i] = acoustic_path[pos] / 3;
            acoustic_path[pos] = render[i];
            pos = (pos + 1) % acoustic_path.size();
        }
        Check(afe.Process(mic, mic, render, {}, output), "echo-only AEC frame");
        if (frame >= 500) {
            input_energy += Energy(mic);
            output_energy += Energy(output.wake);
        }
    }
    Check(output_energy < 0.1 * input_energy, "AEC did not reject correlated speaker echo");
    std::cout << "synthetic echo reduction: " << 10.0 * std::log10(input_energy / output_energy) << " dB\n";
}

}  // namespace

int main() {
    try {
        TestDelaySumAndReset();
        TestMvdrAndPlaybackHold();
        TestAecDryAlignment();
        TestEchoRejection();
        return EXIT_SUCCESS;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
