// Downloads a model file to /data in the background: resumes a partial
// download, checks free space, and installs the file only after its
// SHA-256 matches. Used for the on-device STT model, which is too large
// to ship in the rootfs.

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <memory>
#include <optional>
#include "tr/NetworkPolicy.h"
#include <string>
#include <thread>

namespace lva::tr {

struct ModelSpec {
    std::string           url;
    std::filesystem::path path;    // final install path
    std::uintmax_t        size = 0;
    std::string           sha256;  // lowercase hex
};

class ModelDownloader {
   public:
    enum class Phase { kMissing, kDownloading, kVerifying, kReady, kFailed };

    struct Status {
        Phase       phase   = Phase::kMissing;
        int         percent = 0;
        std::string error;
    };

    ModelDownloader(ModelSpec spec, const NetworkPolicy& policy);
    ~ModelDownloader();

    ModelDownloader(const ModelDownloader&)            = delete;
    ModelDownloader& operator=(const ModelDownloader&) = delete;

    // The installed file exists and has the expected size.
    bool Installed() const;

    // Called at startup and on the main loop. One automatic request per policy
    // generation, with delayed retries only for transient network failures.
    void UpdateAutomatic();

    // Starts the worker unless it is running or the model is installed.
    // The status is kDownloading when this returns.
    bool Start(RequestSource source = RequestSource::Automatic);
    void RequestCancelAutomatic();
    bool AutomaticBusy() const { return source_ == RequestSource::Automatic && running_.load(std::memory_order_acquire); }

    // Stops the worker and waits for it. The partial file is kept.
    void Cancel();

    Status GetStatus() const;

   private:
    enum class Result { kOk, kRetry, kTransient, kFatal, kCancelled };

    void Run();
    Result DownloadOnce();
    Result VerifyAndInstall();
    void SetStatus(Phase phase, int percent, std::string error = {});
    void SetPercent(std::uintmax_t bytes);
    bool SleepUnlessCancelled(int seconds);

    const NetworkPolicy& policy_;
    std::optional<std::uint64_t> automatic_generation_;
    // Published by the worker when running_ becomes false.
    std::optional<std::chrono::steady_clock::time_point> retry_at_;
    RequestSource source_ = RequestSource::Automatic;
    std::unique_ptr<NetworkRequest> request_;
    const ModelSpec             spec_;
    const std::filesystem::path part_path_;

    mutable std::mutex      mu_;
    std::condition_variable cv_;
    Status                  status_;

    std::atomic<bool>          cancel_{false};
    std::atomic<bool>          running_{false};
    std::thread                worker_;
};

}  // namespace lva::tr
