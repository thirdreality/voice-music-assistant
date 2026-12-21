#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <span>
#include <string_view>
#include <vector>

namespace lva::audio {

// HA can send a satellite's audio back to its own Wyoming recognizer.
// The short retry buffer contains only paired frames already sent to HA.
// Release the raw channel only for a sample-exact match to that same turn.
class WakePrefix {
   public:
    static constexpr std::size_t kSamples = 640;  // 40 ms at 16 kHz

    void Remember(std::span<const std::int16_t> first, int pre_roll_ms) {
        std::lock_guard lock(mutex_);
        ClearLocked();
        if (first.size() < kSamples || pre_roll_ms < 40) return;
        const auto [lo, hi] = std::minmax_element(first.begin(), first.begin() + kSamples);
        if (int(*hi) - int(*lo) < 32) return;
        fingerprint_ = Fingerprint(first);
        marker_ = pre_roll_ms / 10;
        expires_ = Clock::now() + std::chrono::seconds(15);
    }

    void Append(std::span<const std::int16_t> stereo) {
        std::lock_guard lock(mutex_);
        if (!marker_ || stereo.size() % 2 || Clock::now() >= expires_) return;
        constexpr std::size_t limit = 2 * kMaxPairedSamples;
        const auto count = std::min(limit - paired_.size(), stereo.size());
        if (!count) return;
        if (paired_.empty()) paired_.reserve(limit);
        paired_.insert(paired_.end(), stereo.begin(), stereo.begin() + count);
    }

    void Expire() {
        std::lock_guard lock(mutex_);
        if (marker_ && Clock::now() >= expires_) ClearLocked();
    }

    void Clear() {
        std::lock_guard lock(mutex_);
        ClearLocked();
    }

    // matched checks the uploaded speech samples independently of whether
    // the caller requests a fallback channel. A prefix hash alone is not
    // enough to change the level of a command already in progress.
    std::size_t Take(std::span<const std::int16_t> pcm, std::vector<std::int16_t>* raw = nullptr,
                     bool* matched = nullptr) {
        std::lock_guard lock(mutex_);
        if (raw) raw->clear();
        if (matched) *matched = false;
        if (marker_ && Clock::now() >= expires_) ClearLocked();
        if (!marker_ || pcm.size() < kSamples ||
            Fingerprint(pcm) != fingerprint_) return 0;
        const auto marker = marker_;
        // The short joined retry only needs the first 1.6 s. After a
        // pause, require a match through the last sample of the request.
        const bool delayed = pcm.size() > 3 * 16000;
        const auto n = delayed ? pcm.size() : std::min(pcm.size(), kJoinedSamples);
        if ((raw || matched) && (marker == 40 || delayed) && n <= paired_.size() / 2) {
            std::size_t i = 0;
            while (i < n && paired_[2 * i] == pcm[i]) ++i;
            if (matched) *matched = i == n;
            if (raw && i == n) {
                raw->resize(n);
                for (i = 0; i < n; ++i) (*raw)[i] = paired_[2 * i + 1];
            }
        }
        ClearLocked();
        return marker;
    }

   private:
    static constexpr std::size_t kJoinedSamples = 16 * 1600;  // 1.6 s
    static constexpr std::size_t kMaxPairedSamples = 5 * 16000;

    void ClearLocked() {
        marker_ = 0;
        std::fill(paired_.begin(), paired_.end(), 0);
        paired_.clear();
    }

    using Clock = std::chrono::steady_clock;
    static std::size_t Fingerprint(std::span<const std::int16_t> pcm) {
        return std::hash<std::string_view>{}({reinterpret_cast<const char*>(pcm.data()),
                                              kSamples * sizeof(std::int16_t)});
    }

    std::mutex mutex_;
    std::vector<std::int16_t> paired_;
    Clock::time_point expires_{};
    std::size_t fingerprint_ = 0;
    std::size_t marker_ = 0;
};

}  // namespace lva::audio
