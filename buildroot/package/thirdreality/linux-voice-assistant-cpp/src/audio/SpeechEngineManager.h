#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <thread>

#include "audio/SanoTts.h"
#include "audio/WhisperStt.h"
#include "audio/WakePrefix.h"

namespace lva::audio {

// The engine thread owns eSpeak (including initialization and teardown).
// Callers are inference/network workers only, never capture or the API loop.
class SpeechEngineManager {
   public:
    enum class Priority { Local, Stt, Tts };
    SpeechEngineManager(WhisperStt::Config stt, SanoTts::Config tts, bool local, int idle_seconds);
    ~SpeechEngineManager();

    // Synchronous. Arguments borrowed by the task remain alive until it returns.
    bool Run(Priority priority, std::atomic<bool>* cancel, std::function<bool()> task);
    // From the streaming TTS callback on the engine thread only.
    // Run at most one waiting recognition between two PCM blocks.
    void YieldToStt();
    std::unique_ptr<ISpeechToText> NewLocalStt();
    void SetLocalListening(bool listening);
    void SetSharing(bool enabled);
    void SetPlaying(bool value) { playing_ = value; }
    bool Playing() const { return playing_; }

    // Inference requires Run(). Local STT reserves its segment between chunks.
    WakePrefix wake_prefix;
    WhisperStt stt;
    SanoTts tts;

   private:
    struct Job {
        Priority priority;
        std::atomic<bool>* cancel;
        std::function<bool()> task;
        std::chrono::steady_clock::time_point queued;
        std::promise<bool> result;
    };
    void Loop();
    void ExecuteNext(std::unique_lock<std::mutex>& lock);
    void CancelExternal();  // mutex_ held

    const bool local_;
    const std::chrono::seconds idle_;
    std::atomic<bool> playing_{false};
    std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<Job> jobs_;
    bool listening_ = false;
    bool enabled_ = false;
    bool stop_ = false;
    std::atomic<bool>* external_ = nullptr;
    std::atomic<bool>* paused_tts_ = nullptr;
    std::thread worker_;
};
}  // namespace lva::audio
