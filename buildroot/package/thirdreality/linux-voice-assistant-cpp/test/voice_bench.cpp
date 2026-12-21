// Offline only. Each record is "id sample_count\n" followed by mono S16_LE.
// stt-paired takes "id pre_roll_ms sample_count\n" and interleaved speech/mic.
#include "audio/ExternalSpeech.h"
#include "audio/WhisperStt.h"
#include "audio/WakeChimeAec.h"
#include "audio/WakePrefix.h"
#include "util/Log.h"
#include "whisper.h"

#include <chrono>
#include <ctime>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <sys/resource.h>

namespace {
using namespace lva::audio;
using Clock = std::chrono::steady_clock;
using Vad = std::unique_ptr<whisper_vad_context, decltype(&whisper_vad_free)>;
using Segments = std::unique_ptr<whisper_vad_segments, decltype(&whisper_vad_free_segments)>;

// A single isolated cue, starting at the first frame. Input channels
// are mic 1, mic 2, left and right loopback. Output is interleaved stereo.
int ReplayCue() {
    WakeChimeAec cue;
    std::int16_t raw[WakeChimeAec::kFrame][4];
    std::int16_t output[WakeChimeAec::kFrame][2];
    tr_afe::PcmFrame first, second, render;
    std::size_t frames = 0;
    double cpu = 0;
    while (std::cin.read(reinterpret_cast<char*>(raw), sizeof(raw))) {
        if (!cue.BeginFrame(true, false)) return 2;
        for (std::size_t i = 0; i < first.size(); ++i) {
            first[i] = raw[i][0];
            second[i] = raw[i][1];
            render[i] = (int(raw[i][2]) + raw[i][3]) >> 1;
        }
        const auto start = std::clock();
        cue.Subtract(render.data(), first.data(), second.data());
        cpu += double(std::clock() - start) / CLOCKS_PER_SEC;
        ++frames;
        for (std::size_t i = 0; i < first.size(); ++i) {
            output[i][0] = first[i];
            output[i][1] = second[i];
        }
        if (!std::cout.write(reinterpret_cast<const char*>(output), sizeof(output))) return 1;
    }
    if (!frames || !std::cin.eof() || std::cin.gcount()) return 2;
    std::cerr << "cpu_us_per_frame=" << cpu * 1e6 / frames << '\n';
    return 0;
}

bool Detect(whisper_vad_context* vad, const std::vector<std::int16_t>& pcm) {
    if (!vad)
        return external_speech::Detect(pcm, external_speech::FrameLevels(pcm)).confirmed;
    std::vector<float> samples;
    samples.reserve(pcm.size());
    for (auto x : pcm) samples.push_back(x / 32768.f);
    Segments segments(whisper_vad_segments_from_samples(
                          vad, whisper_vad_default_params(), samples.data(), samples.size()),
                      whisper_vad_free_segments);
    if (!segments) throw std::runtime_error("Silero inference failed");
    return whisper_vad_segments_n_segments(segments.get()) > 0;
}

// Replay the local satellite upload through the Wyoming wake checks. The
// two channels must be from the same capture, with the AFE delay intact.
bool ReadPaired(int pre_roll_ms, std::vector<std::int16_t>& pcm, std::vector<std::int16_t>& raw) {
    std::vector<std::int16_t> stereo(pcm.size() * 2);
    if (!std::cin.read(reinterpret_cast<char*>(stereo.data()), stereo.size() * sizeof(stereo[0])))
        return false;
    for (std::size_t i = 0; i < pcm.size(); ++i) pcm[i] = stereo[2 * i];
    WakePrefix prefix;
    prefix.Remember(pcm, pre_roll_ms);
    prefix.Append(stereo);
    bool matched = false;
    const auto marker = prefix.Take(pcm, &raw, &matched);
    if (const auto skip = external_speech::AfterWake(pcm, marker)) {
        pcm.erase(pcm.begin(), pcm.begin() + skip);
        raw.clear();
    } else if (matched && external_speech::SoftenJoinedWake(pcm, marker)) {
        raw.clear();
    }
    return true;
}
}  // namespace

int main(int argc, char** argv) {
    const std::string mode = argc > 1 ? argv[1] : "";
    if (mode == "cue" && argc == 2) return ReplayCue();
    const bool playing = mode == "stt-playing";
    const bool paired = mode == "stt-paired";
    const bool transcribe = mode == "stt" || playing || paired;
    if (!((mode == "energy" && argc == 2) ||
          ((mode == "silero" || transcribe) && argc == 3))) {
        std::cerr << "usage: voice_bench cue | energy | silero MODEL | stt MODEL | "
                     "stt-playing MODEL | stt-paired MODEL\n";
        return 2;
    }
    lva::log::SetLevel(lva::log::Level::kError);
    Vad vad(nullptr, whisper_vad_free);
    WhisperStt stt({argc == 3 ? argv[2] : "", 4});
    if (mode == "silero") {
        auto params = whisper_vad_default_context_params();
        params.n_threads = 1;
        params.use_gpu = false;
        vad.reset(whisper_vad_init_from_file_with_params(argv[2], params));
        if (!vad) return 1;
    }
    if (transcribe && !stt.Start()) return 1;
    std::atomic<bool> cancelled{false};
    std::string id;
    while (std::cin >> id) {
        int pre_roll_ms = 0;
        if (paired && (!(std::cin >> pre_roll_ms) || pre_roll_ms < 0 || pre_roll_ms > 400)) return 2;
        std::size_t count;
        if (!(std::cin >> count) || std::cin.get() != '\n' ||
            !count || count > WhisperStt::kMaxExternalSamples) return 2;
        std::vector<std::int16_t> pcm(count), raw;
        if (paired) {
            if (!ReadPaired(pre_roll_ms, pcm, raw)) return 2;
        } else if (!std::cin.read(reinterpret_cast<char*>(pcm.data()), count * sizeof(pcm[0]))) {
            return 2;
        }
        const auto start = Clock::now();
        const auto cpu = std::clock();
        std::string text;
        if (transcribe) {
            if (!stt.DecodeExternal(pcm, cancelled, playing, text, raw)) return 1;
        } else {
            text = Detect(vad.get(), pcm) ? "1" : "0";
        }
        const double cpu_s = double(std::clock() - cpu) / CLOCKS_PER_SEC;
        const double wall_s = std::chrono::duration<double>(Clock::now() - start).count();
        for (auto& c : text)
            if (c == '\n' || c == '\r' || c == '\t') c = ' ';
        std::cout << id << '\t' << cpu_s << '\t' << wall_s << '\t' << text << std::endl;
    }
    rusage usage{};
    if (!getrusage(RUSAGE_SELF, &usage)) std::cerr << "peak_rss_kib=" << usage.ru_maxrss << '\n';
    return std::cin.eof() ? 0 : 2;
}
