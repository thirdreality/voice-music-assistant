#include "audio/PcmRingBuffer.h"

#include <algorithm>
#include <cstring>

namespace lva::audio {

namespace {

std::size_t RoundUpPow2(std::size_t v) noexcept {
    if (v <= 1) return 1;
    --v;
    v |= v >> 1;
    v |= v >> 2;
    v |= v >> 4;
    v |= v >> 8;
    v |= v >> 16;
    if constexpr (sizeof(std::size_t) > 4) {
        v |= v >> 32;
    }
    return v + 1;
}

}  // namespace

PcmRingBuffer::PcmRingBuffer(std::size_t capacity_frames, Channels channels)
    : buf_(RoundUpPow2(std::max<std::size_t>(capacity_frames, 1) *
                      static_cast<std::size_t>(channels))),
      mask_(buf_.size() - 1), channel_count_(static_cast<std::size_t>(channels)) {}

std::size_t PcmRingBuffer::Size() const noexcept {
    const std::size_t h = head_.load(std::memory_order_acquire);
    const std::size_t t = tail_.load(std::memory_order_acquire);
    return h - t;  // unsigned wrap-around math gives the correct delta
}

std::size_t PcmRingBuffer::FreeSpace() const noexcept {
    return Capacity() - Size();
}

void PcmRingBuffer::TrackCapturePositions() {
    capture_positions_.resize(Capacity() / channel_count_);
}

std::size_t PcmRingBuffer::Write(const std::int16_t* src, std::size_t n,
                                 std::optional<CaptureRange> capture) {
    const std::size_t free = FreeSpace();
    const std::size_t to_write = WholeFrames(std::min(n, free));
    if (to_write == 0) return 0;

    const std::size_t h        = head_.load(std::memory_order_relaxed);
    const std::size_t cap      = mask_ + 1;
    const std::size_t pos      = h & mask_;
    const std::size_t first    = std::min(to_write, cap - pos);

    std::memcpy(buf_.data() + pos, src, first * sizeof(std::int16_t));
    if (to_write > first) {
        std::memcpy(buf_.data(), src + first,
                    (to_write - first) * sizeof(std::int16_t));
    }

    if (!capture_positions_.empty()) {
        for (std::size_t i = 0; i < to_write / channel_count_; ++i) {
            auto& position = capture_positions_[((h + i * channel_count_) & mask_) / channel_count_];
            if (capture) position = capture->start + (i + 1) * capture->channels;
            else position.reset();
        }
    }
    head_.store(h + to_write, std::memory_order_release);
    return to_write;
}

std::size_t PcmRingBuffer::Peek(std::int16_t* dst, std::size_t n, std::size_t offset) const noexcept {
    const std::size_t avail   = Size();
    if (offset >= avail || offset != WholeFrames(offset)) return 0;
    const std::size_t to_read = WholeFrames(std::min(n, avail - offset));
    if (to_read == 0) return 0;

    const std::size_t t      = tail_.load(std::memory_order_relaxed) + offset;
    const std::size_t cap    = mask_ + 1;
    const std::size_t pos    = t & mask_;
    const std::size_t first  = std::min(to_read, cap - pos);

    std::memcpy(dst, buf_.data() + pos, first * sizeof(std::int16_t));
    if (to_read > first) {
        std::memcpy(dst + first, buf_.data(),
                    (to_read - first) * sizeof(std::int16_t));
    }

    return to_read;
}

std::size_t PcmRingBuffer::Read(std::int16_t* dst, std::size_t n,
                                std::optional<std::size_t>* capture_end) {
    if (capture_end) capture_end->reset();
    const auto to_read = Peek(dst, n);
    if (to_read == 0) return 0;
    const auto t = tail_.load(std::memory_order_relaxed);
    if (capture_end && !capture_positions_.empty()) {
        const auto last_frame = ((t + to_read - channel_count_) & mask_) / channel_count_;
        *capture_end = capture_positions_[last_frame];
    }
    tail_.store(t + to_read, std::memory_order_release);
    return to_read;
}

std::size_t PcmRingBuffer::WritePosition() const noexcept {
    return head_.load(std::memory_order_acquire);
}

void PcmRingBuffer::KeepLatest(std::size_t n) noexcept {
    const std::size_t h = head_.load(std::memory_order_acquire);
    const std::size_t t = tail_.load(std::memory_order_relaxed);
    tail_.store(h - std::min(WholeFrames(n), h - t), std::memory_order_release);
}

PcmRingBuffer::RetainedAudio PcmRingBuffer::KeepFrom(std::size_t position,
                                                  std::size_t pre_roll) noexcept {
    const std::size_t h = head_.load(std::memory_order_acquire);
    const std::size_t t = tail_.load(std::memory_order_relaxed);
    const std::size_t available = h - t;
    // If the marker has aged out (or history was cleared), keep everything
    // still available as post-detection audio. These counts share one head snapshot.
    const std::size_t after_detection = std::min(h - WholeFrames(position), available);
    const std::size_t before_detection = std::min(WholeFrames(pre_roll), available - after_detection);
    const std::size_t keep = after_detection + before_detection;
    tail_.store(h - keep, std::memory_order_release);
    return {keep, before_detection};
}

void PcmRingBuffer::Reset() noexcept {
    head_.store(0, std::memory_order_relaxed);
    tail_.store(0, std::memory_order_relaxed);
}

}  // namespace lva::audio
