// Run with test/run_target_test.py test/wake_lifetime_test.cpp wakewords/microwakeword 1000
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <thread>

#include "audio/MicroWakeWord.h"
#include "audio/PcmRingBuffer.h"
#include "audio/WakeWordEngine.h"
#include "util/Log.h"

using namespace lva::audio;

static void Check(bool ok, const char* message) {
    if (!ok) {
        std::cerr << message << std::endl;
        std::exit(1);
    }
}

static int ModelMappings() {
    std::ifstream maps("/proc/self/maps");
    Check(maps.good(), "no process maps");
    std::string line;
    int count = 0;
    while (std::getline(maps, line))
        if (line.find(".tflite") != std::string::npos) ++count;
    return count;
}

int main(int argc, char** argv) {
    Check(argc == 3, "supply microwakeword directory and number of switches");
    lva::log::SetLevel(lva::log::Level::kError);
    const std::filesystem::path dir(argv[1]);
    const int rounds = std::stoi(argv[2]);
    Check(rounds > 0, "need at least one switch");
    const int before = ModelMappings();
    {
        using Source = WakeWordEngine::Source;
        PcmRingBuffer pcm(8192), linear(8192);
        pcm.TrackCapturePositions();
        linear.TrackCapturePositions();
        std::array<std::int16_t, 4800> input{};
        std::atomic<unsigned> primary_hits{0}, shadow_hits{0};
        WakeWordEngine primary(pcm), shadow(linear, Source::kLinearAec);
        auto on_detected = [&](Source source, const std::string& id, float,
                               std::optional<std::size_t> capture_end, bool requires_verification) {
            if (id == "stop") return;
            Check(requires_verification == (source == Source::kPostApm), "wrong verification policy");
            Check(capture_end.has_value(), "lost capture position");
            if (source == Source::kPostApm) {
                Check(*capture_end <= input.size(), "wrong primary source");
                ++primary_hits;
            } else {
                Check(*capture_end > input.size(), "wrong shadow source");
                ++shadow_hits;
            }
        };
        primary.SetDetectionCallback(on_detected);
        shadow.SetDetectionCallback(on_detected);
        primary.AddModel(MicroWakeWord::FromConfig(dir / "stop.json"));
        shadow.AddModel(MicroWakeWord::FromConfig(dir / "stop.json"));
        Check(primary.SnapshotModels().size() == 1 && shadow.SnapshotModels().size() == 1, "stop load failed");
        std::mt19937 random(36);
        for (int i = 0; i < rounds; ++i) {
            // Prepare two independent interpreters while the old detectors run.
            const auto path = dir / (i % 2 ? "hey_home_assistant.json" : "alexa.json");
            auto first = MicroWakeWord::FromConfig(path);
            auto second = MicroWakeWord::FromConfig(path);
            Check(first && second, "wake load failed");
            // Force callbacks on silence so this test can wait for real inferences.
            first->SetProbabilityCutoff(-1, 1);  // Every hit needs HA verification.
            second->SetProbabilityCutoff(-1);
            primary.Stop();
            shadow.Stop();
            primary.SetActiveModels({std::move(first)});
            shadow.SetActiveModels({std::move(second)});
            const auto p = primary_hits.load(), s = shadow_hits.load();
            Check(primary.Start() && shadow.Start(), "detector start failed");
            for (auto& sample : input) sample = i % 3 ? static_cast<int16_t>(random()) : 0;
            // Distinct cursor ranges make a swapped detector source observable.
            const PcmRingBuffer::CaptureRange post_range{0, 1}, linear_range{input.size(), 1};
            Check(pcm.Write(input.data(), input.size(), post_range) == input.size() &&
                  linear.Write(input.data(), input.size(), linear_range) == input.size(), "input overflow");
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (primary_hits == p || shadow_hits == s ||
                   pcm.Size() || linear.Size()) {
                Check(std::chrono::steady_clock::now() < deadline, "detector stalled");
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        Check(ModelMappings() > before, "test requires mmap-backed TFLite models");
    }
    const int leaked = ModelMappings() - before;
    std::cout << "switches=" << rounds << " residual model mappings=" << leaked << std::endl;
    Check(leaked == 0, "model mappings leaked after worker shutdown");
}
