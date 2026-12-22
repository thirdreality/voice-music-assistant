#include "audio/SpeechEngineManager.h"

#include "util/Log.h"

#include <algorithm>
#include <pthread.h>

namespace lva::audio {

SpeechEngineManager::SpeechEngineManager(WhisperStt::Config asr, SanoTts::Config voice,
                                         bool local, int idle_seconds)
    : stt(std::move(asr)), tts(std::move(voice)), local_(local), idle_(idle_seconds),
      worker_(&SpeechEngineManager::Loop, this) {}

SpeechEngineManager::~SpeechEngineManager() {
    {
        std::lock_guard lock(mutex_);
        stop_ = true;
        CancelExternal();
    }
    changed_.notify_one();
    worker_.join();
}

void SpeechEngineManager::SetSharing(bool enabled) {
    std::lock_guard lock(mutex_);
    if (enabled == enabled_) return;
    enabled_ = enabled;
    if (!enabled) CancelExternal();
    changed_.notify_one();
}

void SpeechEngineManager::SetLocalListening(bool listening) {
    std::lock_guard lock(mutex_);
    listening_ = listening;
    if (listening) CancelExternal();
}

void SpeechEngineManager::CancelExternal() {
    if (external_) *external_ = true;
    if (paused_tts_) *paused_tts_ = true;
    for (auto& job : jobs_) {
        if (job.priority != Priority::Local) *job.cancel = true;
    }
}

bool SpeechEngineManager::Run(Priority priority, std::atomic<bool>* cancel,
                              std::function<bool()> task) {
    const bool remote = priority != Priority::Local;
    if (remote && !cancel) return false;
    Job job{priority, cancel, std::move(task), std::chrono::steady_clock::now(), {}};
    auto result = job.result.get_future();
    {
        std::lock_guard lock(mutex_);
        if (stop_ || (remote && (!enabled_ || listening_))) return false;
        if (priority == Priority::Stt && jobs_.size() >= 2) {
            // A fresh user utterance should not fail with unavailable just
            // because queued remote TTS jobs are still waiting.
            for (auto it = jobs_.begin(); it != jobs_.end();) {
                if (it->priority == Priority::Tts) {
                    if (it->cancel) *it->cancel = true;
                    it->result.set_value(false);
                    it = jobs_.erase(it);
                } else {
                    ++it;
                }
            }
        }
        if (remote && jobs_.size() >= 2) return false;
        if (!remote) {
            if (external_) *external_ = true;
            if (paused_tts_) *paused_tts_ = true;
        }
        auto next = std::find_if(jobs_.begin(), jobs_.end(),
                                 [priority](auto& j) { return j.priority > priority; });
        jobs_.insert(next, std::move(job));
    }
    changed_.notify_one();
    return result.get();
}

void SpeechEngineManager::ExecuteNext(std::unique_lock<std::mutex>& lock) {
    auto job = std::move(jobs_.front());
    jobs_.pop_front();
    const bool remote = job.priority != Priority::Local;
    if (remote) {
        external_ = job.cancel;
        if (!enabled_ || listening_ || stop_) *external_ = true;
    }
    lock.unlock();
    const auto start = std::chrono::steady_clock::now();
    const auto wait = start - job.queued;
    const bool expired = remote && wait > std::chrono::seconds(5);
    bool ok = false;
    std::exception_ptr failure;
    try {
        if (!remote || (!expired && !*job.cancel)) ok = job.task();
    } catch (...) {
        failure = std::current_exception();
    }
    if (remote) {
        using Ms = std::chrono::duration<double, std::milli>;
        LVA_LOGD("speech", "%s queue=%.1f ms elapsed=%.1f ms result=%s",
                 job.priority == Priority::Stt ? "STT" : "TTS", Ms(wait).count(),
                 Ms(std::chrono::steady_clock::now() - start).count(),
                 expired ? "expired" : *job.cancel ? "cancelled" : ok ? "ok" : "failed");
    }
    lock.lock();
    // The client owns the flag until the promise is fulfilled.
    external_ = nullptr;
    if (failure) job.result.set_exception(failure);
    else job.result.set_value(ok);
}

void SpeechEngineManager::YieldToStt() {
    std::unique_lock lock(mutex_);
    if (jobs_.empty() || jobs_.front().priority != Priority::Stt ||
        !external_ || *external_ || paused_tts_ || stop_) return;
    // STT and TTS own separate model state. Keep the paused request
    // cancellable while the same worker is using the recognizer.
    paused_tts_ = external_;
    ExecuteNext(lock);
    external_ = paused_tts_;
    paused_tts_ = nullptr;
}

void SpeechEngineManager::Loop() {
    pthread_setname_np(pthread_self(), "lva-inference");
    std::unique_lock lock(mutex_);
    bool loaded = false;
    for (;;) {
        if (jobs_.empty() && !stop_) {
            if (loaded && !local_) {
                changed_.wait_for(lock, idle_, [&] { return stop_ || !enabled_ || !jobs_.empty(); });
                if (jobs_.empty() || !enabled_) {
                    lock.unlock();
                    stt.Stop();
                    tts.Stop();
                    loaded = false;
                    lock.lock();
                }
            } else {
                changed_.wait(lock, [&] { return stop_ || !jobs_.empty(); });
            }
        }
        if (jobs_.empty()) {
            if (stop_) break;
            continue;
        }
        ExecuteNext(lock);
        loaded = true;
    }
    lock.unlock();
    stt.Stop();
    tts.Stop();
}

namespace {
// Keep the local utterance (including its VAD state) exclusive across chunks.
class ManagedStt final : public ISpeechToText {
   public:
    explicit ManagedStt(SpeechEngineManager& engines) : engines_(engines) {}
    bool Start() override {
        return engines_.Run(SpeechEngineManager::Priority::Local, nullptr,
                            [this] { return engines_.stt.Start(); });
    }
    void Stop() override { Reset(); }
    void BeginUtterance(bool guard) override {
        engines_.SetLocalListening(true);
        // Wait on the recognition worker for any cancelled network decode to exit.
        engines_.Run(SpeechEngineManager::Priority::Local, nullptr, [this, guard] {
            engines_.stt.BeginUtterance(guard);
            return true;
        });
        active_ = true;
    }
    void AcceptWaveform(const std::int16_t* pcm, std::size_t n) override {
        Run([&] { engines_.stt.AcceptWaveform(pcm, n); });
    }
    void InputFinished() override { Run([&] { engines_.stt.InputFinished(); }); }
    std::string Result() const override { return engines_.stt.Result(); }
    bool IsFinal() const override { return engines_.stt.IsFinal(); }
    void Reset() override {
        if (!active_) return;
        engines_.stt.Reset();
        engines_.SetLocalListening(false);
        active_ = false;
    }
   private:
    void Run(std::function<void()> call) {
        engines_.Run(SpeechEngineManager::Priority::Local, nullptr, [&] {
            call();
            return true;
        });
    }
    SpeechEngineManager& engines_;
    bool active_ = false;
};
}  // namespace

std::unique_ptr<ISpeechToText> SpeechEngineManager::NewLocalStt() {
    return std::make_unique<ManagedStt>(*this);
}
}  // namespace lva::audio
