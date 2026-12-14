
#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace lva::audio {

class MicroFeatures;
class MicroWakeWord;
class OpenWakeWord;
class OpenWakeWordFeatures;
class PcmRingBuffer;

class WakeWordEngine {
   public:
    enum class Source { kPostApm, kLinearAec };

    // The capture cursor is the end of the chunk fed into the detector.
    using DetectionCallback =
        std::function<void(Source source, const std::string& model_id, float prob,
                           std::optional<std::size_t> capture_end, bool requires_verification)>;

    explicit WakeWordEngine(PcmRingBuffer& ring, Source source = Source::kPostApm);
    ~WakeWordEngine();

    WakeWordEngine(const WakeWordEngine&)            = delete;
    WakeWordEngine& operator=(const WakeWordEngine&) = delete;

    void AddModel(std::shared_ptr<MicroWakeWord> model);
    void AddOpenModel(std::shared_ptr<OpenWakeWord> model);
    void SetOpenFeatures(std::unique_ptr<OpenWakeWordFeatures> features);

    void SetActiveModels(std::vector<std::shared_ptr<MicroWakeWord>> new_models);
    void SetActiveOpenModels(std::vector<std::shared_ptr<OpenWakeWord>> new_models);

    void DiscardCaptureHistory();

    void SetDetectionCallback(DetectionCallback cb);

    bool Start();
    void Stop();
    void RequestStop() noexcept { stop_requested_.store(true, std::memory_order_relaxed); }

    std::uint64_t TotalDetections() const noexcept {
        return total_detections_.load(std::memory_order_relaxed);
    }

    std::vector<std::shared_ptr<MicroWakeWord>> SnapshotModels() const;
    std::vector<std::shared_ptr<OpenWakeWord>>  SnapshotOpenModels() const;

    const std::vector<std::shared_ptr<MicroWakeWord>>& Models() const noexcept {
        return models_;
    }
    const std::vector<std::shared_ptr<OpenWakeWord>>& OpenModels() const noexcept {
        return open_models_;
    }

   private:
    void ThreadLoop();
    void NotifyDetection(const std::string& model_id, float prob,
                         std::optional<std::size_t> capture_end, bool requires_verification);

    PcmRingBuffer&  ring_;
    const Source source_;
    std::unique_ptr<MicroFeatures> features_;
    std::unique_ptr<OpenWakeWordFeatures> open_features_;
    std::vector<std::shared_ptr<MicroWakeWord>> models_;
    std::vector<std::shared_ptr<OpenWakeWord>>  open_models_;
    mutable std::mutex models_mtx_;
    std::atomic<bool>  models_changed_{false};

    DetectionCallback on_detected_;
    std::mutex        cb_mtx_;
    std::atomic<bool> discard_history_{false};

    std::thread       thread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stop_requested_{false};
    std::atomic<std::uint64_t> total_detections_{0};
};

}  // namespace lva::audio
