#include "audio/WakeChimeAec.h"

#include <cmath>
#include <cstddef>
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
    TestPassThrough();
    TestCueLifetime();
}
