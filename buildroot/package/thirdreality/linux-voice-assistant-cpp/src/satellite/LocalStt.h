#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace lva::audio { class ISpeechToText; class PcmRingBuffer; }

namespace lva::satellite {

// Runs an ISpeechToText engine on its own thread so the ~1 s decode does not
// block the main loop. Public methods are main-thread only; the engine is
// only touched by the worker.
class LocalStt {
   public:
    struct Options {
        double max_utterance_seconds = 15.0;
        std::string dump_wav_path;  // optional, for mic diagnostics
        std::filesystem::path dump_directory;  // optional, separate WAV per utterance
    };

    LocalStt(std::unique_ptr<lva::audio::ISpeechToText> engine,
             lva::audio::PcmRingBuffer& ring, Options options);
    ~LocalStt();

    LocalStt(const LocalStt&)            = delete;
    LocalStt& operator=(const LocalStt&) = delete;

    void Start();
    void Stop();

    bool Ready() const noexcept {
        return ready_.load(std::memory_order_acquire);
    }

    // Start collecting after wake while the player drains the chime.
    void PrepareUtterance();
    void BeginUtterance(bool include_wake_audio = false, bool guard_wake_chime = false);
    void Cancel();

    // Returned once; empty string = nothing recognized.
    std::optional<std::string> TakeResult();

   private:
    void ThreadMain();
    // Called with mutex_ held so there is only one reader of the ring.
    std::size_t KeepRecentAudio(std::size_t samples_to_keep);
    void WriteDump(const std::vector<std::int16_t>& pcm, std::uint64_t generation,
                   std::int64_t started_ms, const std::string& text) const;

    std::unique_ptr<lva::audio::ISpeechToText> engine_;
    lva::audio::PcmRingBuffer&                 ring_;
    Options                                    options_;

    std::thread       thread_;
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> ready_{false};

    // generation_ bumps on every BeginUtterance()/Cancel() so a result from
    // an older utterance is never delivered.
    std::mutex                 mutex_;
    std::uint64_t              generation_ = 0;
    bool                       active_     = false;
    bool                       guard_wake_chime_ = false;
    bool                       buffering_wake_audio_ = false;
    std::int64_t               started_ms_ = 0;
    std::optional<std::string> result_;
    std::uint64_t              result_generation_ = 0;
};

}  // namespace lva::satellite
