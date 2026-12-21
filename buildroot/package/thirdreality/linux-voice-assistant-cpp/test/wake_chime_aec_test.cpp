#include "audio/WakeChimeAec.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <stdexcept>

namespace {
using lva::audio::WakeChimeAec;
using tr_afe::PcmFrame;

void Check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

PcmFrame Tone(int hz, int amplitude) {
    constexpr double kTau = 6.283185307179586;
    PcmFrame frame{};
    for (std::size_t i = 0; i < frame.size(); ++i)
        frame[i] = std::lround(amplitude * std::sin(kTau * hz * i / tr_afe::kSampleRate));
    return frame;
}

double SquaredError(const PcmFrame& mic, const PcmFrame& expected) {
    double error = 0;
    for (std::size_t i = 0; i < mic.size(); ++i) {
        const double diff = mic[i] - expected[i];
        error += diff * diff;
    }
    return error;
}

void TestDoubleTalk() {
    // Both tones span whole periods per frame. The near-end tone starts with the cue.
    const auto render = Tone(1000, 8000);
    const auto voice = Tone(700, 350);
    WakeChimeAec aec;
    constexpr int kFrames = 20;
    const double voice_energy = SquaredError(voice, {});
    double first_error = 0, second_error = 0;
    for (int frame = 0; frame < kFrames; ++frame) {
        auto first = voice;
        auto second = voice;
        for (std::size_t i = 0; i < render.size(); ++i) {
            first[i] += render[i] / 8;
            second[i] -= render[i] / 12;
        }
        Check(aec.BeginFrame(true, false), "cue ended early");
        aec.Subtract(render.data(), first.data(), second.data());
        // Compare to clean speech so that muting either microphone also fails.
        const double left = SquaredError(first, voice);
        const double right = SquaredError(second, voice);
        first_error += left;
        second_error += right;
        // The first two frames fill the delay history. Include them in the total below.
        if (frame >= 2)
            Check(left < 0.1 * voice_energy && right < 0.1 * voice_energy, "double-talk after warmup");
    }
    const double limit = 0.15 * kFrames * voice_energy;
    Check(first_error < limit && second_error < limit, "excessive speech error including cue onset");
}

void TestQueuedDoubleTalk(int active_frames) {
    const auto voice = Tone(700, 40);
    const auto cue = Tone(1000, 8000);
    WakeChimeAec aec;
    for (int i = 0; i < 10; ++i) {
        auto a = i >= 10 - active_frames ? voice : PcmFrame{};
        auto b = a;
        Check(!aec.BeginPlaybackFrame(true, false, PcmFrame{}.data(), a.data(), b.data()),
              "queued cue started before the DAC");
        Check(!aec.PlaybackStarted(), "pre-DAC speech locked playback gain");
    }
    // The primary is speaking over a weaker echo. Do not learn either
    // channel from the attack, even when the second mic hears only echo.
    auto a = voice, b = Tone(1000, 500);
    for (std::size_t i = 0; i < a.size(); ++i) a[i] += cue[i] / 400;
    const auto original = a;
    Check(aec.BeginPlaybackFrame(true, false, cue.data(), a.data(), b.data()),
          "missed first cue frame");
    aec.Subtract(cue.data(), a.data(), b.data());
    Check(a == original && b == Tone(1000, 500), "cue trained on joined speech");
    for (int i = 0; i < 10; ++i) {
        a = b = Tone(1000, 500);
        aec.BeginFrame(true, false);
        aec.Subtract(cue.data(), a.data(), b.data());
    }
    Check(SquaredError(a, {}) < 0.01 * SquaredError(Tone(1000, 500), {}),
          "dominant echo stayed unfiltered after double talk");
}

void TestQueuedReflections() {
    WakeChimeAec aec;
    const auto voice = Tone(700, 400);
    const auto render = Tone(1000, 8000);
    const auto echo = Tone(1000, 300);
    for (int i = 0; i < 8; ++i)
        aec.BeginPlaybackFrame(true, false, PcmFrame{}.data(), voice.data(), voice.data());
    // A 0.6 correlation is weak evidence on the attack, but enough
    // to track reflected sound once the reference history is full.
    for (int frame = 0; frame < 10; ++frame) {
        auto a = voice, b = voice;
        for (std::size_t i = 0; i < a.size(); ++i) {
            a[i] += echo[i];
            b[i] -= echo[i];
        }
        const auto before = a;
        Check(aec.BeginPlaybackFrame(true, false, render.data(), a.data(), b.data()),
              "queued reflections bypassed");
        aec.Subtract(render.data(), a.data(), b.data());
        if (frame < 2) Check(a == before, "partial reference trained on speech");
        if (frame >= 5)
            Check(SquaredError(a, voice) + SquaredError(b, voice) < 0.1 * SquaredError(echo, {}),
                  "reflected cue masked the command");
    }
}

void TestQueuedReset() {
    const auto voice = Tone(700, 40);
    const auto render = Tone(1000, 8000);
    for (bool gap : {false, true}) {
        WakeChimeAec aec;
        for (int i = 0; i < 160; ++i)
            Check(!aec.BeginPlaybackFrame(true, false, PcmFrame{}.data(), voice.data()),
                  "queued silence used the cue timeout");
        if (!gap) Check(!aec.BeginPlaybackFrame(false, false, nullptr, nullptr), "cancelled cue");
        auto mic = voice;
        Check(aec.BeginPlaybackFrame(true, gap, render.data(), mic.data()), "lost DAC attack on reset");
        aec.Subtract(render.data(), mic.data());
        // A fresh filter must produce exactly the same samples on this frame.
        WakeChimeAec clean;
        auto expected = voice;
        clean.BeginFrame(true, false);
        clean.Subtract(render.data(), expected.data());
        Check(mic == expected && mic != voice, "queued speech survived reset");
    }
}

void TestDelayedEcho() {
    // Distinct delays and opposite polarities exercise off-diagonal terms
    // of the shared factor and both independent microphone fits.
    WakeChimeAec aec;
    PcmFrame previous{};
    std::uint32_t seed = 41;
    for (int n = 0; n < 16; ++n) {
        PcmFrame render{}, first{}, second{};
        for (std::size_t i = 0; i < render.size(); ++i) {
            seed = seed * 1664525u + 1013904223u;
            render[i] = static_cast<int>(seed >> 18) - 8192;
            const auto delayed = [&](std::size_t lag) {
                return i >= lag ? render[i - lag] : previous[render.size() + i - lag];
            };
            first[i] = delayed(12) / 8 + delayed(54) / 32;
            second[i] = delayed(36) / 16 - delayed(120) / 8;
        }
        Check(aec.BeginFrame(true, false), "cue ended during delayed echo");
        const double before = SquaredError(first, {}) + SquaredError(second, {});
        aec.Subtract(render.data(), first.data(), second.data());
        const double after = SquaredError(first, {}) + SquaredError(second, {});
        Check(after < before * 0.1, "delayed stereo echo was not removed");
        previous = render;
    }
}

void TestFrozenPath() {
    WakeChimeAec aec;
    const auto render = Tone(1000, 8000);
    const auto voice = Tone(700, 2400);
    const auto echo = Tone(1000, 800);
    for (int frame = 0; frame < 10; ++frame) {
        auto mic = echo;
        Check(aec.BeginFrame(true, false), "cue ended during warmup");
        aec.Subtract(render.data(), mic.data());
    }
    for (int amplitude : {800, 600, 300, 200, 0, -800}) {
        auto mic = Tone(1000, amplitude);
        for (std::size_t i = 0; i < mic.size(); ++i) mic[i] += voice[i];
        const auto input = mic;
        Check(aec.BeginFrame(true, false), "cue ended during double-talk");
        aec.Subtract(render.data(), mic.data());
        if (amplitude > 200) {
            Check(SquaredError(mic, voice) < 0.01 * SquaredError(input, voice),
                  "frozen path failed to track weaker echo");
        } else {
            Check(SquaredError(mic, input) <= mic.size(), "stale prediction damaged near-end speech");
        }
    }
    auto mic = voice;
    for (std::size_t i = 0; i < mic.size(); ++i) mic[i] += echo[i];
    const auto input = mic;
    Check(aec.BeginFrame(true, true), "discontinuity did not restart cue");
    aec.Subtract(render.data(), mic.data());
    Check(mic == input, "frozen path survived a capture gap");
}

void TestCueDecay() {
    WakeChimeAec aec;
    const auto render = Tone(1000, 8000);
    const auto voice = Tone(700, 600);
    for (int i = 0; i < 12; ++i) {
        auto mic = Tone(1000, i < 10 ? 1000 : 100);
        if (i >= 10)
            for (std::size_t j = 0; j < mic.size(); ++j) mic[j] += voice[j];
        Check(aec.BeginFrame(true, false), "cue ended during decay");
        aec.Subtract(render.data(), mic.data());
        if (i >= 10)
            Check(SquaredError(mic, voice) < 0.01 * SquaredError(voice, {}),
                  "fresh echo estimate overshot a fading cue");
    }
}

void TestPassThrough() {
    WakeChimeAec aec;
    const auto cue = Tone(1000, 8000);
    const auto quiet = Tone(1000, 400);
    const auto loud = Tone(1000, 4000);
    auto first = quiet;
    auto second = loud;
    Check(aec.BeginFrame(true, false), "cue did not start");
    aec.Subtract(cue.data(), first.data(), second.data());
    Check(first == quiet && second == loud, "strong second mic did not protect both channels");

    Check(aec.BeginFrame(true, true), "capture gap did not restart cue");
    const auto noise = Tone(1000, 24);
    auto mic = Tone(1000, 2);
    const auto original = mic;
    aec.Subtract(noise.data(), mic.data());
    Check(mic == original, "noise floor trained the mono filter");
}

void TestAsymmetricCue() {
    const auto render = Tone(1000, 128);
    const auto weak = Tone(1000, 16);
    const auto strong = Tone(1000, 44);
    for (bool reverse : {false, true}) {
        WakeChimeAec aec(7.f);
        for (int i = 0; i < 12; ++i) {
            auto a = weak, b = strong;
            aec.BeginFrame(true, false);
            aec.Subtract(render.data(), reverse ? b.data() : a.data(), reverse ? a.data() : b.data());
            if (i >= 4)
                Check(SquaredError(b, {}) < 0.1 * SquaredError(strong, {}),
                      "asymmetric PDM cue was not removed");
        }
    }
    WakeChimeAec aec(7.f);
    auto a = Tone(1000, 84), b = a;
    const auto near = a;
    aec.BeginFrame(true, false);
    aec.Subtract(render.data(), a.data(), b.data());
    Check(a == near && b == near, "calibration trained on a strong near-end signal");
}

void TestQuietTail() {
    WakeChimeAec aec;
    const auto cue = Tone(1000, 8000);
    const auto tail = Tone(1000, 32);
    const auto quiet = Tone(1000, 4);
    for (int i = 0; i < 30; ++i) {
        auto mic = i < 20 ? Tone(1000, 1000) : quiet;
        Check(aec.BeginFrame(true, false), "cue ended during quiet tail");
        aec.Subtract((i < 20 ? cue : tail).data(), mic.data());
        if (i >= 24)
            Check(SquaredError(mic, {}) < 0.1 * SquaredError(quiet, {}), "weak echo tail passed through");
    }
    Check(aec.BeginFrame(true, true), "failed to reset tail");
    auto mic = quiet;
    aec.Subtract(tail.data(), mic.data());
    Check(mic == quiet, "quiet tail borrowed a fit across a gap");
    PcmFrame stuck{};
    stuck.fill(8000);
    for (int i = 0; i < 6; ++i) {
        auto near = Tone(700, 400);
        Check(aec.BeginFrame(true, false), "cue ended during DC test");
        aec.Subtract(stuck.data(), near.data());
        if (i >= 3) Check(near == Tone(700, 400), "DC reference changed microphone");
    }
}

void TestCueLifetime() {
    const auto render = Tone(1000, 8000);
    const auto echo = Tone(1000, 800);
    for (bool gap : {false, true}) {
        WakeChimeAec aec;
        for (int frame = 0; frame < 150; ++frame) {
            Check(aec.BeginFrame(true, false), "cue timeout too early");
            auto mic = echo;
            aec.Subtract(render.data(), mic.data());
        }
        Check(!aec.BeginFrame(true, false), "stuck cue kept filter active");
        if (!gap) Check(!aec.BeginFrame(false, false), "filter active between cues");
        Check(aec.BeginFrame(true, gap), "cue did not restart");
        PcmFrame silent{};
        aec.Subtract(render.data(), silent.data());
        Check(silent == PcmFrame{}, "previous echo estimate leaked into new cue");
    }
}
}  // namespace

int main() {
    TestDoubleTalk();
    TestQueuedDoubleTalk(10);
    TestQueuedDoubleTalk(4);
    TestQueuedReflections();
    TestQueuedReset();
    TestDelayedEcho();
    TestFrozenPath();
    TestCueDecay();
    TestPassThrough();
    TestAsymmetricCue();
    TestQuietTail();
    TestCueLifetime();
}
