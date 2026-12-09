
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace lva::audio {

class PcmRingBuffer {
   public:
    explicit PcmRingBuffer(std::size_t capacity_samples);

    PcmRingBuffer(const PcmRingBuffer&)            = delete;
    PcmRingBuffer& operator=(const PcmRingBuffer&) = delete;

    std::size_t Capacity() const noexcept { return mask_ + 1; }

    std::size_t Size() const noexcept;

    std::size_t FreeSpace() const noexcept;

    std::size_t Write(const std::int16_t* src, std::size_t n);

    std::size_t Read(std::int16_t* dst, std::size_t n);

    // Monotonic sample position (with unsigned wraparound). A detector may
    // snapshot this from another thread to mark the capture position at wake.
    std::size_t WritePosition() const noexcept;

    // Consumer-only: retain the newest n unread samples without copying.
    // Leave producer headroom when using this to maintain rolling history.
    void KeepLatest(std::size_t n) noexcept;

    // Consumer-only: start at up to pre_roll samples before a previously
    // observed write position. Preserve ALL samples written since detection.
    // Never rewind past data already consumed or cleared.
    struct RetainedAudio {
        std::size_t samples;
        std::size_t pre_roll_samples;
    };
    RetainedAudio KeepFrom(std::size_t position, std::size_t pre_roll) noexcept;

    // Only when the producer and consumer are stopped. Use KeepLatest(0)
    // to discard queued audio while capture is running.
    void Reset() noexcept;

   private:
    std::vector<std::int16_t> buf_;
    std::size_t               mask_;
    std::atomic<std::size_t>  head_{0};
    std::atomic<std::size_t>  tail_{0};
};

}  // namespace lva::audio
