
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace lva::audio {

class PcmRingBuffer {
   public:
    enum class Channels : std::size_t { kMono = 1, kStereo = 2 };

    explicit PcmRingBuffer(std::size_t capacity_frames, Channels channels = Channels::kMono);

    // Enable before producer and consumer start. A wake tap can then store
    // the matching position in the HA capture ring alongside its PCM.
    void TrackCapturePositions();

    PcmRingBuffer(const PcmRingBuffer&)            = delete;
    PcmRingBuffer& operator=(const PcmRingBuffer&) = delete;

    std::size_t Capacity() const noexcept { return mask_ + 1; }
    std::size_t ChannelCount() const noexcept { return channel_count_; }

    // Read/write sizes and cursor positions count interleaved samples.
    std::size_t Size() const noexcept;

    std::size_t FreeSpace() const noexcept;

    struct CaptureRange {
        std::size_t start;
        std::size_t channels;
    };
    std::size_t Write(const std::int16_t* src, std::size_t n,
                      std::optional<CaptureRange> capture = std::nullopt);

    // A reported capture position is the end of the last frame read.
    std::size_t Read(std::int16_t* dst, std::size_t n,
                     std::optional<std::size_t>* capture_end = nullptr);

    // Consumer only. Copy unread whole frames without advancing the tail.
    std::size_t Peek(std::int16_t* dst, std::size_t n, std::size_t offset = 0) const noexcept;

    // Monotonic write cursor in interleaved samples, with unsigned wraparound.
    std::size_t WritePosition() const noexcept;

    // Consumer-only: retain the newest n unread samples without copying.
    // Leave producer headroom when using this to maintain rolling history.
    void KeepLatest(std::size_t n) noexcept;

    // Consumer-only: start at up to pre_roll samples before a previously
    // observed write position. Preserve ALL samples written since detection.
    // Never rewind past data already consumed/cleared.
    struct RetainedAudio {
        std::size_t samples;
        std::size_t pre_roll_samples;
    };
    RetainedAudio KeepFrom(std::size_t position, std::size_t pre_roll) noexcept;

    // Only when the producer and consumer are stopped. Use KeepLatest(0)
    // to discard queued audio while capture is running.
    void Reset() noexcept;

   private:
    std::size_t WholeFrames(std::size_t samples) const noexcept {
        return samples - samples % channel_count_;
    }

    std::vector<std::int16_t> buf_;
    std::vector<std::optional<std::size_t>> capture_positions_;
    std::size_t               mask_;
    const std::size_t         channel_count_;
    std::atomic<std::size_t>  head_{0};
    std::atomic<std::size_t>  tail_{0};
};

}  // namespace lva::audio
