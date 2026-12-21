#include "satellite/LocalStt.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <fstream>

#include <malloc.h>
#include <nlohmann/json.hpp>

#include "audio/ISpeechToText.h"
#include "audio/PcmRingBuffer.h"
#include "audio/WavFile.h"
#include "util/Log.h"

namespace lva::satellite {

namespace {

constexpr const char* kTag = "local-stt";

constexpr int         kSampleRate  = 16000;
constexpr std::size_t kChunkFrames = 1600;  // 100 ms
constexpr std::size_t kWakeAudioSamples = kSampleRate * 550 / 1000;

std::int64_t UnixMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string Normalize(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (const char c : in) {
        out.push_back(static_cast<char>(
            std::tolower(static_cast<unsigned char>(c))));
    }
    const auto first = out.find_first_not_of(' ');
    if (first == std::string::npos) return {};
    const auto last = out.find_last_not_of(' ');
    return out.substr(first, last - first + 1);
}

}  // namespace

LocalStt::LocalStt(std::unique_ptr<lva::audio::ISpeechToText> engine,
                   lva::audio::PcmRingBuffer& ring, Options options)
    : engine_(std::move(engine)), ring_(ring), options_(std::move(options)) {}

LocalStt::~LocalStt() { Stop(); }

void LocalStt::Start() {
    if (thread_.joinable()) return;
    stop_requested_.store(false, std::memory_order_relaxed);
    thread_ = std::thread(&LocalStt::ThreadMain, this);
}

void LocalStt::Stop() {
    if (!thread_.joinable()) return;
    stop_requested_.store(true, std::memory_order_relaxed);
    thread_.join();
}

void LocalStt::PrepareUtterance() {
    std::lock_guard<std::mutex> lk(mutex_);
    KeepRecentAudio(0);
    buffering_wake_audio_ = true;
}

void LocalStt::BeginUtterance(bool include_wake_audio, bool guard_wake_chime) {
    std::lock_guard<std::mutex> lk(mutex_);
    const auto kept = KeepRecentAudio(
        include_wake_audio && buffering_wake_audio_ ? kWakeAudioSamples : 0);
    buffering_wake_audio_ = false;
    guard_wake_chime_ = guard_wake_chime;
    started_ms_ = UnixMs() - static_cast<std::int64_t>(kept * 1000 / kSampleRate);
    ++generation_;
    active_ = true;
    result_.reset();
}

void LocalStt::Cancel() {
    std::lock_guard<std::mutex> lk(mutex_);
    ++generation_;
    active_ = false;
    buffering_wake_audio_ = false;
    KeepRecentAudio(0);
    result_.reset();
}

std::optional<std::string> LocalStt::TakeResult() {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!result_ || result_generation_ != generation_) return std::nullopt;
    auto out = std::move(result_);
    result_.reset();
    return out;
}

std::size_t LocalStt::KeepRecentAudio(std::size_t samples_to_keep) {
    const auto queued = ring_.Size();
    const auto kept = std::min(queued, samples_to_keep);
    std::int16_t scratch[kChunkFrames];
    for (auto remaining = queued - kept; remaining > 0;) {
        remaining -= ring_.Read(scratch, std::min(remaining, kChunkFrames));
    }
    return kept;
}

void LocalStt::WriteDump(const std::vector<std::int16_t>& pcm, std::uint64_t generation,
                         std::int64_t started_ms, const std::string& text) const {
    if (options_.dump_wav_path.empty() && options_.dump_directory.empty()) return;
    const auto wav_name = "utterance-" + std::to_string(generation) + ".wav";
    const std::string path = options_.dump_directory.empty() ? options_.dump_wav_path
                             : (options_.dump_directory / wav_name).string();
    const auto final_ms = UnixMs();
    if (!lva::audio::WriteWavS16Mono(path, pcm, kSampleRate)) {
        LVA_LOGW(kTag, "could not write utterance audio to %s", path.c_str());
        return;
    }
    LVA_LOGI(kTag, "utterance audio written to %s (%.1f s)", path.c_str(),
             static_cast<double>(pcm.size()) / kSampleRate);
    if (options_.dump_directory.empty()) return;

    const auto index = options_.dump_directory / "utterances.jsonl";
    try {
        const nlohmann::json row = {
            {"utterance", generation}, {"wav", wav_name}, {"started_unix_ms", started_ms},
            {"final_unix_ms", final_ms}, {"samples", pcm.size()}, {"text", text},
        };
        std::ofstream file;
        file.exceptions(std::ios::badbit | std::ios::failbit);
        file.open(index, std::ios::app);
        file << row.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) << '\n';
        file.close();
    } catch (const std::exception& error) {
        LVA_LOGW(kTag, "could not write %s: %s", index.c_str(), error.what());
    }
}

void LocalStt::ThreadMain() {
    const auto load_start = std::chrono::steady_clock::now();
    if (!engine_->Start()) {
        LVA_LOGE(kTag, "model load failed; local STT unavailable");
        return;
    }
    malloc_trim(0);
    LVA_LOGI(kTag, "model loaded in %.1f s",
             std::chrono::duration<double>(
                 std::chrono::steady_clock::now() - load_start).count());
    ready_.store(true, std::memory_order_release);

    const auto max_samples = static_cast<std::size_t>(
        options_.max_utterance_seconds * kSampleRate);

    std::vector<std::int16_t> chunk(kChunkFrames);
    std::vector<std::int16_t> dump;
    const bool dump_audio = !options_.dump_wav_path.empty() || !options_.dump_directory.empty();
    std::uint64_t decoding_generation = 0;
    std::int64_t  utterance_started_ms = 0;
    std::chrono::steady_clock::time_point last_input;
    bool          decoding            = false;
    std::size_t   fed_samples         = 0;

    while (!stop_requested_.load(std::memory_order_relaxed)) {
        std::uint64_t want_generation = 0;
        bool          want_active     = false;
        bool          guard_wake_chime = false;
        std::int64_t  want_started_ms = 0;
        std::size_t   got             = 0;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            want_generation = generation_;
            want_active     = active_;
            guard_wake_chime = guard_wake_chime_;
            want_started_ms = started_ms_;
            if (want_active) {
                got = ring_.Read(chunk.data(), chunk.size());
            } else {
                KeepRecentAudio(buffering_wake_audio_ ? kWakeAudioSamples : 0);
            }
        }

        if (!want_active) {
            if (decoding) engine_->Reset();
            decoding = false;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            continue;
        }

        if (!decoding || decoding_generation != want_generation) {
            engine_->BeginUtterance(guard_wake_chime);
            decoding            = true;
            decoding_generation = want_generation;
            fed_samples         = 0;
            last_input = std::chrono::steady_clock::now();
            dump.clear();
            if (dump_audio) utterance_started_ms = want_started_ms;
            LVA_LOGD(kTag, "utterance %llu started",
                     static_cast<unsigned long long>(decoding_generation));
        }

        if (got == 0) {
            if (std::chrono::steady_clock::now() - last_input >= std::chrono::seconds(2)) {
                // A partial command must not be executed across a device interruption.
                std::lock_guard<std::mutex> lk(mutex_);
                if (generation_ == decoding_generation) {
                    result_ = std::string{};
                    result_generation_ = decoding_generation;
                    active_ = false;
                }
                engine_->Reset();
                decoding = false;
                LVA_LOGW(kTag, "capture stalled during utterance");
                continue;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }

        last_input = std::chrono::steady_clock::now();
        engine_->AcceptWaveform(chunk.data(), got);
        fed_samples += got;
        if (dump_audio) {
            dump.insert(dump.end(), chunk.begin(), chunk.begin() + got);
        }

        const bool timed_out = fed_samples >= max_samples;
        if (!engine_->IsFinal() && !timed_out) continue;
        if (timed_out && !engine_->IsFinal()) {
            LVA_LOGI(kTag, "utterance hit %.0f s cap; finishing",
                     options_.max_utterance_seconds);
            engine_->InputFinished();
        }

        std::string text = Normalize(engine_->Result());
        LVA_LOGI(kTag, "final (%.1f s audio): '%s'",
                 static_cast<double>(fed_samples) / kSampleRate,
                 text.c_str());
        bool accepted = false;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (generation_ == decoding_generation) {
                result_            = text;
                result_generation_ = decoding_generation;
                active_            = false;
                accepted           = true;
            }
        }
        if (accepted && dump_audio) WriteDump(dump, decoding_generation, utterance_started_ms, text);
        decoding = false;
        dump.clear();
        dump.shrink_to_fit();
        engine_->Reset();
        malloc_trim(0);
    }

    engine_->Stop();
    ready_.store(false, std::memory_order_release);
}

}  // namespace lva::satellite
