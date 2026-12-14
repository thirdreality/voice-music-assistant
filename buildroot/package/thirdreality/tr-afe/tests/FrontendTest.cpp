#include "tr_afe/Frontend.h"
#include "tr_afe/GainControl.h"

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

double Correlation(const PcmFrame& a, const PcmFrame& b) {
    double product = 0;
    for (std::size_t i = 0; i < a.size(); ++i) product += double(a[i]) * b[i];
    return product / std::sqrt(Energy(a) * Energy(b));
}

void TestDelaySumAndReset() {
    Config config;
    config.mode = SpatialMode::kDelaySum;
    config.has_reference = false;
    Frontend afe(config);
    Output output;
    PcmFrame primary{}, secondary{}, silence{};
    for (unsigned i = 0; i < primary.size(); ++i) {
        primary[i] = std::lround(4000 * std::sin(0.2 * i));
        secondary[i] = primary[i];
    }

    for (int i = 0; i < 8; ++i) Check(afe.Process(primary, secondary, silence, 0, output), "delay-sum frame");
    Check(output.spatial_active && Correlation(output.wake, output.reference_mic) > 0.99,
          "identical microphone sum");
    for (const auto sample : output.speech) Check(std::abs(int(sample)) <= 31130, "output peak limiter");

    for (int i = 0; i < 8; ++i) Check(afe.Process(primary, silence, silence, 0, output), "missing secondary frame");
    Check(!output.spatial_active && Correlation(output.wake, output.reference_mic) > 0.99,
          "secondary failure fallback");
    for (int i = 0; i < 8; ++i) Check(afe.Process(silence, secondary, silence, 0, output), "missing primary frame");
    Check(!output.spatial_active && Correlation(output.wake, output.reference_mic) > 0.99,
          "primary failure fallback");

    Check(afe.Reset(), "reset");
    Check(afe.Process(silence, silence, silence, 0, output), "zero input after reset");
    Check(output.wake == silence && output.speech == silence, "reset leaked old capture");
}

void TestMicFailoverDuringPlayback(SpatialMode mode) {
    Config config;
    config.mode = mode;
    Frontend afe(config);
    std::minstd_rand near_end(51), far_end(183);
    PcmFrame primary{}, secondary{}, render{};
    Output output;
    for (int frame = 0; frame < 36; ++frame) {
        for (std::size_t i = 0; i < primary.size(); ++i) {
            const auto speech = static_cast<std::int16_t>(int(near_end() % 10001) - 5000);
            primary[i] = frame < 12 || frame >= 24 ? speech : 0;
            secondary[i] = frame < 24 ? speech : 0;
            render[i] = static_cast<std::int16_t>(int(far_end() % 1001) - 500);
        }
        Check(afe.Process(primary, secondary, render, 0, output), "playback failover frame");
        Check(output.playback_active, "playback guard unexpectedly expired");
        // Allow mic-health debouncing, spatial/AEC latency and the crossfade.
        if (frame == 23 || frame == 35) {
            Check(Energy(output.reference_mic) > 1e6 && Energy(output.wake) > 1e6,
                  "healthy microphone stayed silent after fallback changed");
        }
    }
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
    Check(output.wake[delay] > 0 && output.speech[delay] > 0, "AEC framing changed the alignment");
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

PcmFrame Tone(int amplitude) {
    PcmFrame frame;
    for (std::size_t i = 0; i < frame.size(); ++i) {
        frame[i] = std::lround(amplitude * std::sin(0.157079633 * i));
    }
    return frame;
}

void TestWakeGainAcrossCommand() {
    GainControl wake(GainControl::Target::kWake);
    const auto process = [&](int amplitude, int frames, bool playback = false) {
        PcmFrame frame;
        for (int i = 0; i < frames; ++i) {
            frame = Tone(amplitude);
            wake.Process(frame.data(), frame.size(), playback);
        }
        return Energy(frame) / Energy(Tone(amplitude));
    };

    // Half amplitude retains one quarter of the input energy.
    process(4000, 16);
    Check(process(16000, 4) >= 0.249, "wake gain compressed the start of the command");
    Check(process(4000, 8) >= 0.249, "wake gain suppressed the following syllable");
    PcmFrame peak{};
    peak[0] = -32768;
    wake.Process(peak.data(), peak.size(), false);
    Check(peak[0] >= -31130 && peak[0] <= -16384, "wake transient outside gain limits");
    Check(process(16000, 5, true) < 0.1, "wake gain floor leaked into playback");

    wake.Reset();
    Check(process(24, 10) > 1., "weak wake speech lost its boost");
    Check(process(100, 150) < 0.1, "wake gain floor amplified sustained noise");
}

void TestSpeechBoost() {
    const auto energy = [](int db, int amplitude, int frames, bool playback) {
        GainControl gain(GainControl::Target::kSpeech);
        gain.SetSpeechBoostDb(db);
        PcmFrame frame{};
        for (int i = 0; i < 110; ++i) gain.Process(frame.data(), frame.size(), false);
        for (int i = 0; i < frames; ++i) {
            frame = Tone(amplitude);
            gain.Process(frame.data(), frame.size(), playback);
            for (auto x : frame) Check(std::abs(x) <= 31130, "boost bypassed peak limiter");
        }
        return Energy(frame);
    };
    GainControl base(GainControl::Target::kSpeech), boosted(GainControl::Target::kSpeech);
    boosted.SetSpeechBoostDb(12);
    for (int i = 0; i < 150; ++i) {
        auto x = Tone(20), y = x;
        base.Process(x.data(), x.size(), false);
        boosted.Process(y.data(), y.size(), false);
        Check(x == y, "steady background boosted during startup");
    }
    for (int i = 0; i < 20; ++i) {
        auto x = Tone(300), y = x;
        base.Process(x.data(), x.size(), false);
        boosted.Process(y.data(), y.size(), false);
        if (i == 19) Check(Energy(y) > Energy(x), "missing pre-playback boost");
    }
    auto x = Tone(300), y = x;
    base.Process(x.data(), x.size(), true);
    boosted.Process(y.data(), y.size(), true);
    Check(x == y, "speech boost leaked into first playback frame");
    const double normal = energy(0, 24, 25, false);
    const double ratio = energy(6, 24, 25, false) / normal;
    Check(ratio > 3.9 && ratio < 4.1, "expected 6 dB speech boost");
    Check(energy(99, 24, 25, false) == energy(12, 24, 25, false), "boost range");
    Check(energy(12, 24, 25, true) == energy(0, 24, 25, true), "boost during playback");
    Check(energy(12, 100, 150, false) == energy(0, 100, 150, false), "idle noise boosted");
    Check(energy(12, 0, 25, false) == 0, "nonzero silence");
    energy(12, 30000, 25, false);
}

void TestAutomaticGain() {
    GainControl gain(GainControl::Target::kSpeech);
    const auto process = [&](int amplitude, int frames, bool playback = false) {
        PcmFrame frame;
        for (int i = 0; i < frames; ++i) {
            frame = Tone(amplitude);
            gain.Process(frame.data(), frame.size(), playback);
        }
        return std::sqrt(Energy(frame) / frame.size());
    };

    process(0, 40);
    const double quiet = process(24, 18);
    const double near = process(4000, 18);
    Check(quiet > 650 && quiet < 1000 && near > 650 && near < 1000,
          "soft and close speech should both approach the speech target");
    Check(process(100, 150) < 34, "steady noise exceeded the -60 dBFS idle ceiling");

    gain.Reset();
    process(0, 120);
    const double before = process(12, 1, true);
    PcmFrame transient{};
    transient[0] = 28000;
    gain.Process(transient.data(), transient.size(), true);
    Check(transient[0] > 30000 && transient[0] <= 31130, "PCM peak limiter");
    const double after = process(12, 15, true);
    Check(after > 0.9 * before && after <= 1.01 * before, "playback transient changed the idle gain");
}

}  // namespace

int main() {
    try {
        TestDelaySumAndReset();
        TestMicFailoverDuringPlayback(SpatialMode::kDelaySum);
        TestMicFailoverDuringPlayback(SpatialMode::kMvdr);
        TestMvdrAndPlaybackHold();
        TestAecDryAlignment();
        TestEchoRejection();
        TestSpeechBoost();
        TestAutomaticGain();
        TestWakeGainAcrossCommand();
        return EXIT_SUCCESS;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
