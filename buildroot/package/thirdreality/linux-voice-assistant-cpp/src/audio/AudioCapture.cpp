#include "audio/AudioCapture.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <vector>

#include <alsa/asoundlib.h>
#include <pthread.h>
#include <pulse/error.h>
#include <pulse/sample.h>
#include <pulse/pulseaudio.h>

#include "audio/AfeTestCapture.h"
#include "audio/PcmRingBuffer.h"
#include "audio/WakeChimeAec.h"
#include "audio/WebRtcProcessor.h"
#include "util/Log.h"

namespace lva::audio {

namespace {

constexpr const char* kTag         = "capture";
constexpr unsigned    kSampleRate  = 16'000;
constexpr unsigned    kMonoChannels = 1;
constexpr const char* kClientName  = "linux-voice-assistant-cpp";
constexpr const char* kStreamName  = "wake-word capture";
constexpr auto kInputTimeout = std::chrono::seconds(2);
using Clock = std::chrono::steady_clock;

}  // namespace

AudioCapture::AudioCapture(const Options& opts, PcmRingBuffer& ring)
    : opts_(opts), ring_(ring) {}

void AudioCapture::AddTap(PcmRingBuffer& ring) {
    if (running_.load(std::memory_order_relaxed)) {
        LVA_LOGW(kTag, "AddTap called after Start; ignoring");
        return;
    }
    taps_.push_back(&ring);
}

void AudioCapture::AddWakeTap(PcmRingBuffer& ring) {
    if (running_.load(std::memory_order_relaxed)) {
        LVA_LOGW(kTag, "AddWakeTap called after Start; ignoring");
        return;
    }

    ring.TrackCapturePositions();
    wake_taps_.push_back(&ring);
}


void AudioCapture::AddLinearWakeTap(PcmRingBuffer& ring) {
    if (opts_.frames_per_read != 160) {
        LVA_LOGW(
            kTag,
            "linear AEC wake path requires 160-frame periods; "
            "configured frames_per_read=%zu, so the shadow wake "
            "path will be unavailable",
            opts_.frames_per_read);
    }

    if (running_.load(std::memory_order_relaxed)) {
        LVA_LOGW(kTag, "AddLinearWakeTap called after Start; ignoring");
        return;
    }
    ring.TrackCapturePositions();
    linear_wake_taps_.push_back(&ring);
}

void AudioCapture::SetProcessor(WebRtcProcessor* processor) {
    if (running_.load(std::memory_order_relaxed)) {
        LVA_LOGW(kTag, "SetProcessor called after Start; ignoring");
        return;
    }
    processor_ = processor;
}

void AudioCapture::SetAfeNoiseLevel(int noise) {
    afe_noise_.store(noise, std::memory_order_relaxed);
}

void AudioCapture::SetMicMuted(bool muted) {
    // After this returns the main loop can safely clear outstanding detections
    // and history. An old capture period can no longer publish into any tap.
    std::lock_guard<std::mutex> lock(publication_mutex_);
    const auto epoch = mic_epoch_.load(std::memory_order_relaxed);
    if (static_cast<bool>(epoch & 1u) != muted) {
        mic_epoch_.store(epoch + 1, std::memory_order_release);
    }
}

AudioCapture::~AudioCapture() {
    Stop();
}

bool AudioCapture::Start() {
    if (running_.load(std::memory_order_relaxed)) {
        LVA_LOGD(kTag, "Start: already running, ignoring");
        return true;
    }
    stop_requested_.store(false, std::memory_order_relaxed);
    samples_captured_.store(0, std::memory_order_relaxed);
    test_take_started_ = false;
    dropped_samples_  = 0;
    last_drop_log_at_ = 0;

    if (opts_.backend == Backend::kAlsa) {
        const auto valid_ref = [this](int ch) {
            return ch == -1 || (ch >= 0 && static_cast<unsigned>(ch) < opts_.alsa_channels &&
                                static_cast<unsigned>(ch) != opts_.mic_channel);
        };
        const auto [a, b] = opts_.ref_channels;
        if (opts_.mic_channel >= opts_.alsa_channels || !valid_ref(a) || !valid_ref(b) ||
            (b >= 0 && (a < 0 || a == b))) {
            LVA_LOGE(kTag, "invalid ALSA mic/reference routing (%u, %d,%d for %u channels)",
                     opts_.mic_channel, a, b, opts_.alsa_channels);
            return false;
        }
    }
    if (opts_.afe) {
        const auto valid_ref = [](int channel) {
            return channel == -1 || channel == 2 || channel == 3;
        };
        const auto [left, right] = opts_.ref_channels;
        if (opts_.backend != Backend::kAlsa || opts_.alsa_channels != 4 ||
            opts_.mic_channel > 1 || opts_.frames_per_read != tr_afe::kFrameSamples ||
            !valid_ref(left) || !valid_ref(right) || (right >= 0 && (left < 0 || left == right))) {
            LVA_LOGE(kTag, "dual-mic AFE needs four ALSA channels, microphones 0/1 and refs 2/3");
            return false;
        }
        try {
            frontend_ = std::make_unique<tr_afe::Frontend>(*opts_.afe);
        } catch (const std::exception& error) {
            LVA_LOGE(kTag, "dual-mic AFE initialization failed: %s", error.what());
            return false;
        }
    } else if (!processor_) {
        // Capture without WebRTC filters still uses the shared gain stage.
        bypass_processor_ = std::make_unique<WebRtcProcessor>(0, false);
        processor_ = bypass_processor_.get();
    }

    const auto epoch = mic_epoch_.load(std::memory_order_acquire);
    // A requested QA take must report a setup failure to its caller.
    if (!opts_.test_capture_dir.empty() && !OpenAlsa()) return false;
    interrupted_.store(false, std::memory_order_relaxed);
    running_.store(true, std::memory_order_relaxed);
    thread_ = std::thread(&AudioCapture::CaptureLoop, this, epoch);
    return true;
}

bool AudioCapture::OpenAlsa() {
    snd_pcm_t* pcm = nullptr;
    int rc = ::snd_pcm_open(&pcm, opts_.alsa_device.c_str(),
                            SND_PCM_STREAM_CAPTURE, SND_PCM_NONBLOCK);
    if (rc < 0) {
        LVA_LOGE(kTag, "snd_pcm_open(%s) failed: %s",
                 opts_.alsa_device.c_str(), ::snd_strerror(rc));
        return false;
    }

    snd_pcm_hw_params_t* hw = nullptr;
    snd_pcm_hw_params_alloca(&hw);

    if ((rc = ::snd_pcm_hw_params_any(pcm, hw)) < 0) {
        LVA_LOGE(kTag, "hw_params_any: %s", ::snd_strerror(rc));
        ::snd_pcm_close(pcm); return false;
    }
    if ((rc = ::snd_pcm_hw_params_set_access(
             pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED)) < 0) {
        LVA_LOGE(kTag, "set_access: %s", ::snd_strerror(rc));
        ::snd_pcm_close(pcm); return false;
    }
    if ((rc = ::snd_pcm_hw_params_set_format(
             pcm, hw, SND_PCM_FORMAT_S16_LE)) < 0) {
        LVA_LOGE(kTag, "set_format S16_LE: %s", ::snd_strerror(rc));
        ::snd_pcm_close(pcm); return false;
    }
    if ((rc = ::snd_pcm_hw_params_set_channels(
             pcm, hw, opts_.alsa_channels)) < 0) {
        LVA_LOGE(kTag, "set_channels %u: %s",
                 opts_.alsa_channels, ::snd_strerror(rc));
        ::snd_pcm_close(pcm); return false;
    }
    unsigned rate = kSampleRate;
    if ((rc = ::snd_pcm_hw_params_set_rate_near(
             pcm, hw, &rate, nullptr)) < 0) {
        LVA_LOGE(kTag, "set_rate_near %u: %s",
                 kSampleRate, ::snd_strerror(rc));
        ::snd_pcm_close(pcm); return false;
    }
    if (rate != kSampleRate) {
        LVA_LOGW(kTag, "alsa gave us rate %u, expected %u",
                 rate, kSampleRate);
    }

    snd_pcm_uframes_t period_frames = opts_.frames_per_read;
    if ((rc = ::snd_pcm_hw_params_set_period_size_near(
             pcm, hw, &period_frames, nullptr)) < 0) {
        LVA_LOGE(kTag, "set_period_size_near: %s",
                 ::snd_strerror(rc));
        ::snd_pcm_close(pcm); return false;
    }
    snd_pcm_uframes_t buffer_frames = kSampleRate / 2;
    if ((rc = ::snd_pcm_hw_params_set_buffer_size_near(
             pcm, hw, &buffer_frames)) < 0) {
        LVA_LOGE(kTag, "set_buffer_size_near: %s",
                 ::snd_strerror(rc));
        ::snd_pcm_close(pcm); return false;
    }

    if ((rc = ::snd_pcm_hw_params(pcm, hw)) < 0) {
        LVA_LOGE(kTag, "snd_pcm_hw_params commit: %s",
                 ::snd_strerror(rc));
        ::snd_pcm_close(pcm); return false;
    }

    if (frontend_ && rate != tr_afe::kSampleRate) {
        LVA_LOGE(kTag, "dual-mic AFE needs 16000 Hz capture; got %u Hz", rate);
        ::snd_pcm_close(pcm);
        return false;
    }

    if (!opts_.test_capture_dir.empty() && !test_capture_) {
        if (rate != tr_afe::kSampleRate || opts_.alsa_channels != AfeTestCapture::kChannels ||
            opts_.frames_per_read != tr_afe::kFrameSamples || opts_.mic_channel > 1) {
            LVA_LOGE(kTag, "AFE QA capture needs 16000 Hz, four channels and 160-sample frames");
            ::snd_pcm_close(pcm);
            return false;
        }
        try {
            test_capture_ = std::make_unique<AfeTestCapture>(AfeTestCapture::Settings{
                opts_.test_capture_dir, opts_.test_capture_seconds, opts_.alsa_device,
                opts_.mic_channel, opts_.ref_channels, opts_.afe,
            });
        } catch (const std::exception& error) {
            LVA_LOGE(kTag, "AFE QA capture: %s", error.what());
            ::snd_pcm_close(pcm);
            return false;
        }
    }

    alsa_handle_ = pcm;
    LVA_LOGD(kTag,
             "started alsa (device=%s rate=%u ch=%u period=%lu "
             "buffer=%lu mic_ch=%u ref=(%d,%d))",
             opts_.alsa_device.c_str(), rate, opts_.alsa_channels,
             static_cast<unsigned long>(period_frames),
             static_cast<unsigned long>(buffer_frames),
             opts_.mic_channel,
             opts_.ref_channels[0], opts_.ref_channels[1]);
    return true;
}

void AudioCapture::CaptureLoop(std::uint64_t epoch) {
    ::pthread_setname_np(::pthread_self(), "lva-capture");
    auto retry = std::chrono::milliseconds(250);
    while (!stop_requested_.load(std::memory_order_relaxed)) {
        read_frames_ = false;
        if (opts_.backend == Backend::kAlsa) {
            if (alsa_handle_ || OpenAlsa()) ThreadLoopAlsa(epoch);
        } else {
            ThreadLoopPulse(epoch);
        }
        if (stop_requested_.load(std::memory_order_relaxed)) break;
        g_speaker_playing.store(false, std::memory_order_relaxed);
        if (processor_) processor_->ResetEcho();
        // Opening a fresh capture stream discards all unread server/driver
        // backlog, including any Pulse fragment still held by the old stream.
        const auto current_epoch = mic_epoch_.load(std::memory_order_acquire);
        if (current_epoch != epoch) {
            epoch = current_epoch;
            continue;
        }
        interrupted_.store(true, std::memory_order_release);
        // Preserve a completed diagnostic take; the next open records live audio only.
        if (test_capture_) {
            test_capture_.reset();
            opts_.test_capture_dir.clear();
        }
        if (read_frames_) retry = std::chrono::milliseconds(250);
        const auto next = Clock::now() + retry;
        LVA_LOGW(kTag, "capture unavailable; retry in %lld ms", static_cast<long long>(retry.count()));
        while (!stop_requested_.load(std::memory_order_relaxed) &&
               (Clock::now() < next || Interrupted())) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        retry = std::min(retry * 2, std::chrono::milliseconds(4000));
        epoch = mic_epoch_.load(std::memory_order_acquire);
    }
}

void AudioCapture::Stop() {
    if (!running_.load(std::memory_order_relaxed)) return;

    // The capture thread closes the handle; closing it here would race a
    // blocking read.
    stop_requested_.store(true, std::memory_order_relaxed);

    if (thread_.joinable()) {
        thread_.join();
    }
    test_capture_.reset();
    running_.store(false, std::memory_order_relaxed);
    LVA_LOGD(kTag, "stopped (captured %llu samples)",
             static_cast<unsigned long long>(
                 samples_captured_.load(std::memory_order_relaxed)));
}

std::optional<PcmRingBuffer::CaptureRange> AudioCapture::PublishSpeech(
    const std::int16_t* speech, const std::int16_t* raw, std::size_t n) {
    const PcmRingBuffer::CaptureRange capture{ring_.WritePosition(), ring_.ChannelCount()};
    std::size_t written;
    if (ring_.ChannelCount() == 2) {
        interleaved_speech_.resize(n * 2);
        for (std::size_t i = 0; i < n; ++i) {
            interleaved_speech_[2 * i] = speech[i];
            interleaved_speech_[2 * i + 1] = raw[i];
        }
        written = ring_.Write(interleaved_speech_.data(), interleaved_speech_.size()) / 2;
    } else {
        written = ring_.Write(speech, n);
    }
    if (written < n) {
        const std::size_t dropped = n - written;
        const auto total = dropped_samples_.fetch_add(dropped, std::memory_order_relaxed) + dropped;
        if (total - last_drop_log_at_ >= 160'000) {
            LVA_LOGW(kTag,
                     "ring overrun: %llu samples dropped since start",
                     static_cast<unsigned long long>(total));
            last_drop_log_at_ = total;
        }
    }
    for (PcmRingBuffer* tap : taps_) {
        tap->Write(speech, n);
    }
    samples_captured_.fetch_add(written, std::memory_order_relaxed);
    if (written < n) return std::nullopt;
    return capture;
}

void AudioCapture::ThreadLoopPulse(std::uint64_t epoch) {
    std::vector<std::int16_t> chunk(opts_.frames_per_read);
    std::vector<std::int16_t> wake(chunk.size());
    const bool paired = ring_.ChannelCount() == 2;
    std::vector<std::int16_t> raw(paired ? chunk.size() : 0);
    const std::size_t bytes_per_read = chunk.size() * sizeof(std::int16_t);

    // The simple API can block indefinitely in read(). Dispatching a nonblocking
    // mainloop on this worker gives both connection and capture a finite deadline.
    std::unique_ptr<pa_mainloop, decltype(&pa_mainloop_free)> loop(pa_mainloop_new(), pa_mainloop_free);
    if (!loop) return;
    std::unique_ptr<pa_context, decltype(&pa_context_unref)> context(
        pa_context_new(pa_mainloop_get_api(loop.get()), kClientName), pa_context_unref);
    if (!context || pa_context_connect(context.get(), nullptr, PA_CONTEXT_NOAUTOSPAWN, nullptr) < 0) return;
    std::unique_ptr<pa_stream, decltype(&pa_stream_unref)> stream(nullptr, pa_stream_unref);
    const pa_sample_spec spec{PA_SAMPLE_S16LE, kSampleRate, kMonoChannels};
    pa_buffer_attr attr{};
    attr.maxlength = static_cast<std::uint32_t>(-1);
    attr.fragsize = pa_usec_to_bytes(opts_.buffer_latency_us, &spec);
    // A freshly started PulseAudio daemon may still be opening its source.
    auto deadline = Clock::now() + std::chrono::seconds(5);
    std::size_t filled = 0;
    const char* data = nullptr;
    std::size_t available = 0;
    processor_->ResetCaptureGain();
    while (!stop_requested_.load(std::memory_order_relaxed) &&
           mic_epoch_.load(std::memory_order_acquire) == epoch && Clock::now() < deadline) {
        // A peek pins PulseAudio's shared memory. Dispatching a disconnect
        // while it is pinned can make this worker wait for its own drop().
        // Drain multi-frame fragments before dispatching any more events.
        if (available == 0 && pa_mainloop_iterate(loop.get(), 0, nullptr) < 0) break;
        const auto state = pa_context_get_state(context.get());
        if (!PA_CONTEXT_IS_GOOD(state)) break;
        if (state == PA_CONTEXT_READY && !stream) {
            stream.reset(pa_stream_new(context.get(), kStreamName, &spec, nullptr));
            if (!stream || pa_stream_connect_record(stream.get(),
                    opts_.source.empty() ? nullptr : opts_.source.c_str(), &attr,
                    PA_STREAM_ADJUST_LATENCY) < 0) break;
        }
        if (stream && !PA_STREAM_IS_GOOD(pa_stream_get_state(stream.get()))) break;
        if (stream && pa_stream_get_state(stream.get()) == PA_STREAM_READY && available == 0) {
            const void* fragment = nullptr;
            if (pa_stream_peek(stream.get(), &fragment, &available) < 0) break;
            data = static_cast<const char*>(fragment);  // null with size > 0 denotes silence
        }
        if (available == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }
        const auto bytes = std::min(available, bytes_per_read - filled);
        auto* destination = reinterpret_cast<char*>(chunk.data()) + filled;
        if (data) {
            std::memcpy(destination, data, bytes);
            data += bytes;
        } else {
            std::memset(destination, 0, bytes);
        }
        available -= bytes;
        filled += bytes;
        if (available == 0 && pa_stream_drop(stream.get()) < 0) break;
        if (filled < bytes_per_read) continue;
        deadline = Clock::now() + kInputTimeout;
        read_frames_ = true;
        filled = 0;
        // Keep the capture device running but discard muted input before it
        // reaches processing, STT, wake-word taps or the HA audio ring.
        if (epoch & 1u) continue;
        if (paired) std::copy(chunk.begin(), chunk.end(), raw.begin());
        const auto processed = processor_->ProcessCapture(
            chunk, wake, {}, {}, {.speech_boost_db = speech_boost_db_.load(std::memory_order_relaxed)});
        g_speaker_playing.store(processed.playback_active, std::memory_order_relaxed);
        std::lock_guard<std::mutex> publish(publication_mutex_);
        if (mic_epoch_.load(std::memory_order_acquire) != epoch) continue;
        // Publish the HA frames before the detector can mark their position.
        const auto capture = PublishSpeech(chunk.data(), raw.data(), chunk.size());
        for (PcmRingBuffer* tap : wake_taps_) {
            tap->Write(wake.data(), wake.size(), capture);
        }
    }

    // Stop and mic-epoch changes can interrupt a partially consumed fragment.
    if (available != 0) pa_stream_drop(stream.get());
    if (!stop_requested_.load(std::memory_order_relaxed) &&
        mic_epoch_.load(std::memory_order_acquire) == epoch) {
        LVA_LOGW(kTag, "pulse input interrupted: %s",
                 Clock::now() >= deadline ? "capture timeout" : pa_strerror(pa_context_errno(context.get())));
    }
    if (stream) pa_stream_disconnect(stream.get());
    pa_context_disconnect(context.get());
    LVA_LOGD(kTag, "pulse thread exiting");
}

void AudioCapture::ThreadLoopAlsa(std::uint64_t epoch) {
    const std::size_t period = opts_.frames_per_read;
    const unsigned    nch    = opts_.alsa_channels;
    std::vector<std::int16_t> il(period * nch);
    std::vector<std::int16_t> mic(period);
    std::vector<std::int16_t> wake(period);
    std::vector<std::int16_t> ref(period);
    const bool paired = ring_.ChannelCount() == 2;
    std::vector<std::int16_t> raw(paired ? period : 0);

    std::vector<std::int16_t> linear_wake_frame(period);

    const int  ref_a = opts_.ref_channels[0];
    const int  ref_b = opts_.ref_channels[1];
    const bool have_ref     = (ref_a >= 0);
    const bool single_ref   = (ref_a >= 0 && ref_b < 0);
    const auto render = have_ref ? rtc::ArrayView<const std::int16_t>(ref)
                                 : rtc::ArrayView<const std::int16_t>{};
    const auto linear = linear_wake_taps_.empty() ? rtc::ArrayView<std::int16_t>{}
                                                  : rtc::ArrayView<std::int16_t>(linear_wake_frame);
    const unsigned mic_ch   = opts_.mic_channel;
    bool reset_frontend = true;
    bool frontend_failed = false;
    WakeChimeAec chime_aec(opts_.afe ? opts_.afe->capture_gain_db : 0.f);
    bool cleaning_chime = false;

    snd_pcm_t* pcm = static_cast<snd_pcm_t*>(alsa_handle_);
    if (test_capture_ && !test_take_started_) {
        test_capture_->Begin();
        test_take_started_ = true;
    }
    auto deadline = Clock::now() + kInputTimeout;
    std::size_t filled = 0;

    while (!stop_requested_.load(std::memory_order_relaxed)) {
        if (pcm == nullptr || Clock::now() >= deadline ||
            mic_epoch_.load(std::memory_order_acquire) != epoch) break;

        // Nonblocking reads can split a 10 ms period. Keep mic and reference
        // interleaved until complete. Reopening on a mute edge drops the prefix.
        snd_pcm_sframes_t r = ::snd_pcm_readi(pcm, il.data() + filled * nch, period - filled);
        const bool record_test_frame = test_capture_ && test_capture_->WantsFrame();
        if (r == -EAGAIN || r == 0) {
            const int wait = ::snd_pcm_wait(pcm, 50);
            if (wait >= 0) continue;
            r = wait;
        }
        if (r == -EINTR) continue;
        if (r < 0) {
            const int err = static_cast<int>(r);
            // snd_pcm_recover may sleep indefinitely while resuming a suspended
            // device. Reopen after suspend through the bounded outer retry instead.
            if (err == -EPIPE) {
                if (!stop_requested_.load(std::memory_order_relaxed)) {
                    LVA_LOGW(kTag, "alsa readi %s; recovering",
                             ::snd_strerror(err));
                }
                if (::snd_pcm_recover(pcm, err, /*silent=*/1) < 0) {
                    if (!stop_requested_.load(std::memory_order_relaxed)) {
                        LVA_LOGE(kTag, "snd_pcm_recover failed");
                    }
                    break;
                }
                // After an xrun mic/ref are misaligned; reset the AEC.
                filled = 0;
                if (processor_ != nullptr && have_ref) {
                    processor_->ResetEcho();
                }
                reset_frontend = true;
                continue;
            }
            if (!stop_requested_.load(std::memory_order_relaxed)) {
                LVA_LOGE(kTag, "alsa readi: %s", ::snd_strerror(err));
            }
            break;
        }
        filled += static_cast<std::size_t>(r);
        if (filled < period) continue;
        filled = 0;

        deadline = Clock::now() + kInputTimeout;
        read_frames_ = true;
        if (epoch & 1u) continue;
        for (std::size_t i = 0; i < period; ++i) {
            const std::int16_t* row = il.data() + i * nch;
            mic[i] = row[mic_ch];
            if (have_ref) {
                if (single_ref) {
                    ref[i] = row[ref_a];
                } else {
                    const int32_t s =
                        static_cast<int32_t>(row[ref_a]) +
                        static_cast<int32_t>(row[ref_b]);
                    ref[i] = static_cast<std::int16_t>(s >> 1);
                }
            }
        }

        const bool gap_before = reset_frontend;
        const auto playback = playback_.load(std::memory_order_relaxed);
        const bool isolated_cue = playback == Playback::kWakeChime && have_ref &&
                                  period == WakeChimeAec::kFrame;
        tr_afe::PcmFrame secondary;
        if (frontend_) {
            for (std::size_t i = 0; i < period; ++i)
                secondary[i] = il[i * nch + (1 - mic_ch)];
        }
        const bool chime = chime_aec.BeginPlaybackFrame(isolated_cue, reset_frontend, ref.data(),
                                                         mic.data(), frontend_ ? secondary.data() : nullptr);
        if (chime != cleaning_chime) {
            cleaning_chime = chime;
            LVA_LOGD(kTag, "wake chime AEC %s", chime ? "started" : "ended");
        }
        const int boost_db = speech_boost_db_.load(std::memory_order_relaxed);
        const int noise_level = afe_noise_.load(std::memory_order_relaxed);
        if (frontend_) {
            tr_afe::PcmFrame primary{}, loopback{};
            for (std::size_t i = 0; i < period; ++i) {
                primary[i] = mic[i];
                loopback[i] = ref[i];
            }
            if (chime) {
                chime_aec.Subtract(loopback.data(), primary.data(), secondary.data());
            }
            const bool player_active = playback == Playback::kWakeChime
                ? chime_aec.PlaybackStarted() : (playback != Playback::kIdle);
            tr_afe::Output output;
            if ((reset_frontend && !frontend_->Reset()) ||
                !frontend_->Process(primary, secondary, loopback, noise_level, output, boost_db,
                                    player_active, chime)) {
                if (!frontend_failed) LVA_LOGW(kTag, "dual-mic AFE failed; resetting stream");
                frontend_failed = true;
                reset_frontend = true;
                continue;
            }
            frontend_failed = false;
            reset_frontend = false;
            g_speaker_playing.store(output.playback_active, std::memory_order_relaxed);
            std::lock_guard<std::mutex> publish(publication_mutex_);
            if (mic_epoch_.load(std::memory_order_acquire) != epoch) continue;
            // HA can select the unprocessed channel for STT. Follow Auto's
            // debounced mic failover there too, keeping raw PCM bit-exact.
            const bool use_secondary = opts_.afe->mode == tr_afe::SpatialMode::kAuto &&
                                       !output.diagnostics.primary_ok && output.diagnostics.secondary_ok;
            if (use_secondary) {
                for (std::size_t i = 0; i < period; ++i) mic[i] = il[i * nch + (1 - mic_ch)];
            }
            const auto capture = PublishSpeech(output.speech.data(), mic.data(), period);
            for (PcmRingBuffer* tap : wake_taps_) tap->Write(output.wake.data(), period, capture);
            // Write silence during convergence and gaps in playback to keep
            // detector history aligned and prevent joining unrelated syllables.
            for (auto* tap : linear_wake_taps_)
                tap->Write(output.linear_wake.data(), period, capture);
            if (record_test_frame) {
                test_capture_->Append(il.data(), output.wake.data(), output.speech.data(),
                                      output.reference_mic.data(), noise_level,
                                      output.wake_gain, output.speech_gain, gap_before,
                                      output.playback_active, output.spatial_active, output.diagnostics);
            }
            continue;
        }

        if (reset_frontend) processor_->ResetCaptureGain();
        reset_frontend = false;
        if (paired) std::copy(mic.begin(), mic.end(), raw.begin());
        if (chime) chime_aec.Subtract(ref.data(), mic.data());
        const auto processed = processor_->ProcessCapture(
            mic, wake, render, linear, {.speech_boost_db = boost_db, .chime_cleaned = chime});
        g_speaker_playing.store(processed.playback_active, std::memory_order_relaxed);
        std::lock_guard<std::mutex> publish(publication_mutex_);
        if (mic_epoch_.load(std::memory_order_acquire) != epoch) continue;

        const auto capture = PublishSpeech(mic.data(), raw.data(), period);
        for (PcmRingBuffer* tap : wake_taps_) tap->Write(wake.data(), period, capture);
        if (processed.linear_valid) {
            // This tap retains the linear AEC detector's original level.
            for (PcmRingBuffer* tap : linear_wake_taps_) {
                tap->Write(linear_wake_frame.data(), linear_wake_frame.size(), capture);
            }
        }
        if (record_test_frame) {
            test_capture_->Append(il.data(), wake.data(), mic.data(),
                                  processed.linear_valid ? linear_wake_frame.data() : nullptr,
                                  noise_level, processed.wake_gain, processed.speech_gain,
                                  gap_before, processed.playback_active, -1);
        }
    }

    if (test_capture_ && mic_epoch_.load(std::memory_order_acquire) == epoch) test_capture_->Seal();

    // The capture thread owns handle teardown (see Stop()).
    if (pcm != nullptr) {
        ::snd_pcm_close(pcm);
        alsa_handle_ = nullptr;
    }
    LVA_LOGD(kTag, "alsa thread exiting");
}

}  // namespace lva::audio
