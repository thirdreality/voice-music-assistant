#include "tr_afe/Frontend.h"
#include "tr_afe/GainControl.h"
#include "../src/Beamformer.h"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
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

void TestPlaybackStartAndRecovery() {
    Config config;
    config.mode = SpatialMode::kDelaySum;
    Frontend afe(config);
    Output output;
    PcmFrame a{}, b{}, render{};
    std::minstd_rand rng(87);
    for (int frame = 0; frame < 80; ++frame) {
        if (frame == 16) Check(afe.Reset(), "reset during render");
        for (unsigned i = 0; i < a.size(); ++i) {
            a[i] = int(rng() % 1201) - 600;
            b[i] = frame >= 32 && frame < 48 ? 0 : a[i] / 2;
            render[i] = int(rng() % 1001) - 500;
        }
        Check(afe.Process(a, b, render, 0, output), "continuous playback");
        Check(output.playback_active, "missing playback");
        if (frame == 15 || frame == 31 || frame == 79)
            Check(output.spatial_active, "fixed sum frozen during playback");
        if (frame == 47) Check(!output.spatial_active, "dead channel stayed in beam");
    }
}

void TestAutoAndLinearWake() {
    constexpr int kWarmupFrames = 150;
    constexpr int kResetFrame = 210;
    Config config;
    config.mode = SpatialMode::kAuto;
    config.linear_wake = true;
    Frontend afe(config);
    std::minstd_rand rng(42);
    PcmFrame a{}, b{}, render{}, silence{};
    Output out;
    for (int frame = 0; frame < 300; ++frame) {
        for (std::size_t i = 0; i < a.size(); ++i) {
            a[i] = int(rng() % 2001) - 1000;
            b[i] = frame < 30 ? -a[i] : a[i];
            render[i] = int(rng() % 4001) - 2000;
        }
        if (frame == kResetFrame) Check(afe.Reset(), "auto reset");
        Check(afe.Process(a, b, render, 0, out), "auto playback");
        const auto& d = out.diagnostics;
        Check(!d.weights_ready && !d.warmup_frames && d.mvdr_mix == 0.f,
              "render trained as a target");
        if (frame < 30) Check(!out.spatial_active, "anti-phase pair cancelled");
        if (frame == 60 || frame == 240) Check(d.sum_mix == 1.f, "missing auto fallback");
        if (frame < kWarmupFrames || frame >= kResetFrame)
            Check(!d.linear_valid && out.linear_wake == silence, "unguarded linear wake");
        if (frame == 180) {
            Check(d.linear_valid && Energy(out.linear_wake) > 0, "linear wake missing");
            Check(d.learning == Learning::DoubleTalk, "near-end signal did not protect learning");
        }
    }
    Check(afe.Reset(), "auto reset after render");
    Check(afe.Process(silence, silence, silence, 0, out), "auto silence");
    Check(!out.playback_active && !out.spatial_active && out.wake == silence &&
          out.speech == silence && out.linear_wake == silence, "auto reset leaked audio");
}

void TestQuietFailover() {
    Config config;
    config.mode = SpatialMode::kAuto;
    config.has_reference = false;
    Frontend afe(config);
    Output out;
    PcmFrame weak{};
    for (std::size_t i = 0; i < weak.size(); ++i) weak[i] = (i % 16 < 8) ? 10 : -10;
    for (int i = 0; i < 12; ++i) Check(afe.Process({}, weak, {}, 0, out), "quiet failover");
    Check(!out.diagnostics.primary_ok && out.diagnostics.secondary_ok && Energy(out.wake) > 0,
          "weak voice lost with dead primary");
    for (int i = 0; i < 20; ++i) Check(afe.Process(weak, weak, {}, 0, out), "quiet recovery");
    Check(out.diagnostics.primary_ok && out.diagnostics.sum_mix == 1.f, "pair did not recover");
}

void TestQuietPlayback() {
    Config config;
    config.mode = SpatialMode::kAuto;
    config.linear_wake = true;
    Frontend afe(config);
    PcmFrame quiet{}, near{};
    Output out;
    for (std::size_t i = 0; i < quiet.size(); ++i) {
        quiet[i] = (i % 8 < 4) ? 6 : -6;
        near[i] = (i % 20 < 10) ? 60 : -60;
    }
    Check(afe.Process(near, near, quiet, 0, out) && !out.playback_active, "idle render gate");
    for (int i = 0; i < 180; ++i) {
        Check(afe.Process(near, near, quiet, 0, out, 12, true), "quiet playback");
        Check(out.playback_active && out.diagnostics.render_active && out.diagnostics.player_active,
              "low volume missed by playback guard");
        Check(!out.diagnostics.weights_ready, "music trained as target");
    }
    Check(out.diagnostics.linear_valid, "quiet render did not feed AEC");
    for (int i = 0; i < 40; ++i) Check(afe.Process(near, near, {}, 0, out, 12, true), "render lost");
    Check(out.playback_active && !out.diagnostics.render_active && !out.diagnostics.linear_valid,
          "missing loopback treated as valid render");
    for (int i = 0; i < 31; ++i) Check(afe.Process(near, near, quiet, 0, out), "player stopped");
    Check(!out.playback_active, "stale playback guard");
}

void TestQuietPlaybackAfterPeak() {
    Config config;
    config.mode = SpatialMode::kAuto;
    config.linear_wake = true;
    for (bool render_peak : {false, true}) {
        Frontend afe(config);
        Output out;
        PcmFrame mic{}, render{};
        std::array<std::int16_t, 45> path{};
        std::size_t pos = 0;
        std::minstd_rand rng(100);
        double input = 0, residual = 0, near = 0, linear = 0;
        for (int frame = 0; frame < 1000; ++frame) {
            for (std::size_t i = 0; i < mic.size(); ++i) {
                render[i] = int(rng() % 41) - 20;
                mic[i] = path[pos] / 2;
                path[pos] = render[i];
                pos = (pos + 1) % path.size();
                if (frame >= 850) mic[i] += (i % 32 < 16) ? 36 : -36;
            }
            // One peak must not disable low-level AEC for the rest of the track.
            if (frame == 400) (render_peak ? render : mic)[5] = 25000;
            Check(afe.Process(mic, mic, render, 0, out, 0, true), "quiet playback after peak");
            const int peak_frame = render_peak ? 400 : 402;
            if (frame == peak_frame || frame == peak_frame + 150)
                Check(!out.diagnostics.linear_valid && !Energy(out.linear_wake), "linear gain step");
            if (frame >= 650 && frame < 850) {
                input += Energy(mic);
                residual += Energy(out.wake);
            }
            if (frame >= 900) {
                near += Energy(out.wake);
                linear += Energy(out.linear_wake);
            }
        }
        Check(residual < 0.2 * input, "quiet AEC failed to recover");
        Check(near > input, "near speech suppressed after gain recovery");
        // The injected 36-count signal should retain the extra two bits
        // of headroom on the independent tap after either gain recovers.
        Check(linear > 100 * input, "quiet linear wake lost quantization headroom");
    }
}

void TestQuietDoubleTalk() {
    Config config;
    config.mode = SpatialMode::kAuto;
    Frontend afe(config);
    Output output;
    std::minstd_rand rng(46876);
    PcmFrame primary{}, secondary{}, render{};

    // Two speaker harmonics and a much weaker, unrelated near-end tone.
    // Measure the two components separately so silence cannot pass.
    constexpr double step = 6.283185307179586 / kSampleRate;
    const auto playback = [](int t) {
        return 12. * std::sin(step * 375 * t) + 8. * std::sin(step * 750 * t);
    };
    const auto near = [](int t) { return 2. * std::sin(step * 1017 * t); };
    double echo_cos = 0, echo_sin = 0, near_cos = 0, near_sin = 0;
    constexpr int warmup = 240;
    constexpr int frames = 500;
    for (int frame = 0; frame < warmup + frames; ++frame) {
        for (std::size_t i = 0; i < kFrameSamples; ++i) {
            const int t = frame * int(kFrameSamples) + int(i);
            render[i] = std::lround(playback(t));
            primary[i] = std::lround(0.075 * playback(t - 45) + int(rng() % 7) - 3 + near(t));
            secondary[i] = std::lround(0.10 * playback(t - 47) + int(rng() % 7) - 3 + near(t - 1));
        }
        Check(afe.Process(primary, secondary, render, 0, output, 0, true), "quiet double talk");
        if (frame < warmup) continue;
        for (std::size_t i = 0; i < kFrameSamples; ++i) {
            const double phase = step * (frame * kFrameSamples + i);
            echo_cos += output.wake[i] * std::cos(375 * phase);
            echo_sin += output.wake[i] * std::sin(375 * phase);
            near_cos += output.wake[i] * std::cos(1017 * phase);
            near_sin += output.wake[i] * std::sin(1017 * phase);
        }
    }
    constexpr double scale = 2. / (frames * kFrameSamples);
    const double echo = scale * std::hypot(echo_cos, echo_sin);
    const double voice = scale * std::hypot(near_cos, near_sin);
    Check(voice > 4.0 && echo < 0.15 * voice, "quiet double talk lost near tone or retained echo");
    std::cout << "quiet double talk: echo=" << echo << " near=" << voice << '\n';
}

void TestWeakPair() {
    Beamformer spatial(SpatialMode::kAuto);
    Diagnostics state;
    state.primary_ok = state.secondary_ok = true;
    state.learning = Learning::Target;
    FloatFrame a{}, b{}, beam{}, reference{};
    std::minstd_rand rng(625);
    double single = 0, mixed = 0;
    for (int frame = 0; frame < 120; ++frame) {
        for (std::size_t i = 0; i < a.size(); ++i) {
            const float voice = i % 20 < 10 ? 2.f : -2.f;
            a[i] = (voice + int(rng() % 17) - 8) / 32768.f;
            b[i] = (voice + int(rng() % 17) - 8) / 32768.f;
        }
        spatial.Process(a, b, state, beam, reference);
        if (frame < 10) continue;
        for (std::size_t i = 0; i < a.size(); ++i) {
            const float voice = i % 20 < 10 ? 2.f : -2.f;
            single += std::pow(32768.f * reference[i] - voice, 2);
            mixed += std::pow(32768.f * beam[i] - voice, 2);
        }
    }
    Check(mixed < 0.8 * single, "weak speech did not benefit from the second mic");
    state.secondary_ok = false;
    state.learning = Learning::BadPair;
    spatial.Process(a, {}, state, beam, reference);
    Check(beam == reference && !state.sum_mix, "weak mix survived a failed mic");
}

void TestDirectionalBackground(float level) {
    Beamformer spatial(SpatialMode::kAuto);
    Diagnostics state;
    state.primary_ok = state.secondary_ok = true;
    state.learning = Learning::Target;
    FloatFrame a{}, b{}, beam{}, reference{}, speech{};
    std::minstd_rand rng(924);
    float last = 0.f;
    double input = 0, filtered = 0;
    bool separate = false;
    for (int frame = 0; frame < 260; ++frame) {
        for (std::size_t i = 0; i < a.size(); ++i) {
            const float background = int(rng() % 401) - 200;
            a[i] = level * (background + int(rng() % 161) - 80) / 32768.f;
            b[i] = level * (last + int(rng() % 161) - 80) / 32768.f;
            last = background;
        }
        spatial.Process(a, b, state, beam, reference, &speech);
        if (frame < 190) continue;
        separate |= speech != beam;
        Check(state.sum_mix == 0.f, "raw microphones reintroduced the directional background");
        for (std::size_t i = 0; i < a.size(); ++i) {
            input += reference[i] * reference[i];
            filtered += beam[i] * beam[i];
        }
    }
    Check(separate == (level < 1.f), "weak compensation was not isolated to speech");
    Check(filtered < 0.7 * input, "persistent directional noise was not attenuated");
    spatial.Reset();
    for (int frame = 0; frame < 220; ++frame) {
        for (auto& x : a) x = (int(rng() % 401) - 200) / 32768.f;
        spatial.Process(a, a, state, beam, reference);
    }
    Check(beam == reference, "identical microphone inputs were cancelled");
}

void TestOffAxisSum() {
    // Test the sum before gain ramps and quantization.
    Beamformer spatial(SpatialMode::kAuto);
    Diagnostics state;
    state.primary_ok = state.secondary_ok = true;
    state.learning = Learning::Target;
    FloatFrame a{}, b{}, beam{}, reference{};
    std::minstd_rand rng(63);
    // A 2-sample offset cancels 4 kHz in a fixed sum, even though the
    // stronger 400 Hz component makes the pair look coherent overall.
    constexpr int margin = 4;
    std::array<std::int16_t, 30 * kFrameSamples + 2 * margin> source{};
    for (std::size_t i = 0; i < source.size(); ++i) {
        const double phase = 6.283185307179586 * i / kSampleRate;
        source[i] = std::lround(90 * std::sin(400 * phase) + 30 * std::sin(4000 * phase)) +
                    int(rng() % 51) - 25;
    }
    for (int lag : {-2, 2, -4, 4, 0}) {
        for (int frame = 0; frame < 30; ++frame) {
            for (std::size_t i = 0; i < kFrameSamples; ++i) {
                const int t = margin + frame * int(kFrameSamples) + int(i);
                a[i] = source[t] / 32768.f;
                b[i] = source[t - lag] / 32768.f;
            }
            spatial.Process(a, b, state, beam, reference);
            if (frame >= 15) {
                Check(state.sum_mix == 1.f, "off-axis pair fell back to one mic");
                for (std::size_t i = 0; i < kFrameSamples; ++i)
                    Check(std::abs(beam[i] - reference[i]) < 1e-7f, "off-axis sum misaligned");
            }
        }
    }
    spatial.Reset();
    spatial.Process({}, {}, state, beam, reference);
    Check(beam == FloatFrame{} && reference == FloatFrame{}, "stale alignment after reset");
}

void TestCalibration() {
    Config config;
    config.mode = SpatialMode::kAuto;
    config.has_reference = false;
    config.secondary_gain_db = -6.0206f;
    config.secondary_delay_samples = 1.f;
    config.invert_secondary = true;
    Frontend afe(config);
    Output out;
    PcmFrame a{}, b{};
    std::minstd_rand rng(74);
    int previous = 0;
    for (int frame = 0; frame < 50; ++frame) {
        for (std::size_t i = 0; i < a.size(); ++i) {
            a[i] = previous;
            previous = int(rng() % 2001) - 1000;
            b[i] = -2 * previous;
        }
        Check(afe.Process(a, b, {}, 0, out), "calibrated pair");
    }
    Check(out.diagnostics.sum_mix == 1.f && Correlation(out.wake, out.reference_mic) > 0.99,
          "calibration failed to align polarity and delay");
}

void TestMvdrAndPlaybackHold(SpatialMode mode) {
    Config config;
    config.mode = mode;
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
    Check(spatial_frames > 10 && output.diagnostics.mvdr_mix == 1.f, "MVDR did not learn the synthetic target");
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
    if (mode == SpatialMode::kAuto) {
        for (int frame = 0; frame < 300; ++frame) {
            for (std::size_t i = 0; i < a.size(); ++i) {
                a[i] = int(rng() % 601) - 300;
                b[i] = int(rng() % 601) - 300;
            }
            Check(afe.Process(a, b, {}, 0, output), "quiet after playback");
        }
        Check(!output.diagnostics.weights_ready && output.diagnostics.mvdr_mix == 0.f,
              "old direction survived the pause");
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

void TestEchoRejection(SpatialMode mode, bool quiet = false) {
    Config config;
    config.mode = mode;
    Frontend afe(config);
    Output output;
    std::minstd_rand rng(39);
    std::array<std::int16_t, 45> acoustic_path{};
    std::size_t pos = 0;
    double input_energy = 0, output_energy = 0;
    PcmFrame mic{}, render{};
    for (int frame = 0; frame < 700; ++frame) {
        for (unsigned i = 0; i < render.size(); ++i) {
            render[i] = quiet ? int(rng() % 41) - 20 : int(rng() % 16001) - 8000;
            mic[i] = acoustic_path[pos] / (quiet ? 2 : 3);
            acoustic_path[pos] = render[i];
            pos = (pos + 1) % acoustic_path.size();
        }
        Check(afe.Process(mic, mic, render, {}, output, 0, quiet), "echo-only AEC frame");
        if (frame >= 500) {
            input_energy += Energy(mic);
            output_energy += Energy(output.wake);
        }
    }
    Check(output_energy < 0.1 * input_energy, "AEC did not reject correlated speaker echo");
    std::cout << (mode == SpatialMode::kAuto ? "auto " : "delay sum ")
              << (quiet ? "quiet " : "") << "synthetic echo reduction: " << 10.0 * std::log10(input_energy / output_energy) << " dB\n";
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

void TestAutoWakeGain() {
    GainControl automatic(GainControl::Target::kAutoWake);
    GainControl original(GainControl::Target::kWake);
    PcmFrame frame{};
    for (int i = 0; i < 120; ++i) {
        frame = Tone(3);
        automatic.Process(frame.data(), frame.size(), false);
    }
    // Let gain settle on a weak lead-in before louder syllables arrive.
    for (int i = 0; i < 45; ++i) {
        frame = Tone(16);
        automatic.Process(frame.data(), frame.size(), false);
    }
    for (int amplitude : {64, 16, 48, 16}) {
        for (int i = 0; i < 6; ++i) {
            frame = Tone(amplitude);
            const float gain = automatic.Process(frame.data(), frame.size(), false);
            Check(std::abs(gain - 4.f) < 0.01f, "Auto wake gain followed weak syllables");
        }
    }
    for (int i = 0; i < 150; ++i) {
        frame = Tone(100);
        automatic.Process(frame.data(), frame.size(), false);
    }
    Check(Energy(frame) < 0.1 * Energy(Tone(100)), "Auto wake amplified sustained noise");
    automatic.Reset();
    frame.fill(0);
    frame[0] = -32768;
    automatic.Process(frame.data(), frame.size(), false);
    Check(frame[0] >= -31130, "Auto wake transient clipped");
    automatic.Reset();
    for (int amplitude : {16, 80, 12000, 40, 500}) {
        for (int i = 0; i < 15; ++i) {
            auto x = Tone(amplitude), y = x;
            automatic.Process(x.data(), x.size(), true);
            original.Process(y.data(), y.size(), true);
            Check(x == y, "Auto wake changed playback gain after reset");
        }
    }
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

void TestFarFieldGain() {
    GainControl standard(GainControl::Target::kSpeech), far(GainControl::Target::kFarFieldSpeech);
    for (int i = 0; i < 180; ++i) {
        auto x = Tone(i < 120 ? 2 : 14), y = x;
        const bool playing = i >= 160;
        standard.Process(x.data(), x.size(), playing);
        far.Process(y.data(), y.size(), playing);
        if (i < 120 || playing) Check(x == y, "far gain changed background or playback");
        if (i == 150) Check(Energy(y) > 2 * Energy(x), "weak speech not lifted");
        for (auto sample : y) Check(std::abs(int(sample)) <= 31130, "far speech clipping");
    }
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
        for (auto mode : {SpatialMode::kDelaySum, SpatialMode::kMvdr, SpatialMode::kAuto}) {
            TestMicFailoverDuringPlayback(mode);
        }
        TestPlaybackStartAndRecovery();
        TestAutoAndLinearWake();
        TestQuietFailover();
        TestQuietPlayback();
        TestQuietPlaybackAfterPeak();
        TestQuietDoubleTalk();

        TestWeakPair();
        TestDirectionalBackground(1.f);
        TestDirectionalBackground(0.05f);
        TestOffAxisSum();
        TestCalibration();
        TestMvdrAndPlaybackHold(SpatialMode::kMvdr);
        TestMvdrAndPlaybackHold(SpatialMode::kAuto);

        TestAecDryAlignment();
        TestEchoRejection(SpatialMode::kDelaySum);
        TestEchoRejection(SpatialMode::kAuto);
        TestEchoRejection(SpatialMode::kAuto, true);

        TestSpeechBoost();
        TestFarFieldGain();
        TestAutomaticGain();
        TestWakeGainAcrossCommand();
        TestAutoWakeGain();
        return EXIT_SUCCESS;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
