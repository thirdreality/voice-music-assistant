// Run with script/tests/run_capture_recovery.py (QEMU, ALSA null and a private PulseAudio server).
#include "audio/AudioCapture.h"
#include "audio/ISpeechToText.h"
#include "satellite/LocalStt.h"

#include <alsa/asoundlib.h>
#include <pulse/pulseaudio.h>
#include <array>
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <iostream>
#include <thread>

using namespace std::chrono_literals;
using lva::audio::AudioCapture;
using lva::audio::PcmRingBuffer;
namespace {
enum class Input { silence, speech, failed, stalled, fragmented, prefix };
std::atomic<Input> input{Input::silence};
// Capture worker only. A new stream starts at the beginning of the sequence.
unsigned fragment_index = 0, next_frame = 0;
std::atomic<bool> fail_open{false};
std::atomic<int> opens{0}, handles{0}, reads{0};

// Inject fragments between two Pulse mainloop iterations, or hold a successful
// ALSA read after the driver picked up its frame and before it returns to LVA.
std::atomic<bool> pulse_edge{}, freeze_next{}, frozen{}, release_read{};
bool pulse_fragment_held = false;  // capture worker, checked again after join
std::atomic<unsigned> payload_samples{}, delivered{}, ready_polls{};
std::array<std::int16_t, 3200> fragment{};

void PauseForEdge() {
    if (!freeze_next.exchange(false)) return;
    frozen.store(true);
    while (!release_read.load()) std::this_thread::sleep_for(1ms);
}

template <class Predicate> void Wait(Predicate ready) {
    const auto deadline = std::chrono::steady_clock::now() + 8s;
    while (!ready()) {
        assert(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(5ms);
    }
}

class Stt final : public lva::audio::ISpeechToText {
   public:
    bool Start() override { return true; }
    void Stop() override {}
    void Reset() override {}
    void InputFinished() override {}
    void AcceptWaveform(const std::int16_t*, std::size_t) override { heard = true; }
    std::string Result() const override { return "partial command"; }
    bool IsFinal() const override { return false; }
    std::atomic<bool> heard{false};
};

void TestLocalStall() {
    PcmRingBuffer ring(4096);
    auto engine = std::make_unique<Stt>();
    auto* stt = engine.get();
    lva::satellite::LocalStt local(std::move(engine), ring, {});
    local.Start();
    Wait([&] { return local.Ready(); });
    local.BeginUtterance();
    std::int16_t sample = 1;
    ring.Write(&sample, 1);
    Wait([&] { return stt->heard.load(); });
    std::optional<std::string> result;
    Wait([&] { result = local.TakeResult(); return result.has_value(); });
    assert(result->empty());
    local.Stop();
}

void TestAlsa(Input fault, bool missing) {
    PcmRingBuffer ring(16000);
    AudioCapture::Options options;
    options.backend = AudioCapture::Backend::kAlsa;
    options.alsa_device = "null";
    options.ref_channels = {-1, -1};
    AudioCapture capture(options, ring);
    capture.SetMicMuted(false);
    input = Input::speech;
    fail_open = missing;
    assert(capture.Start());
    if (!missing) {
        Wait([&] { return ring.Size() > 0; });
        input = fault;
    }
    Wait([&] { return capture.Interrupted(); });
    assert(handles == 0);
    ring.KeepLatest(0);
    input = Input::silence;
    fail_open = false;
    const auto attempts = opens.load();
    capture.SetMicMuted(true);
    const auto before_read = reads.load();
    capture.AcknowledgeInterruption();
    Wait([&] { return reads.load() > before_read + 3; });
    assert(ring.Size() == 0 && opens == attempts + 1 && handles == 1);
    capture.SetMicMuted(false);
    Wait([&] { return ring.Size() >= 160; });
    std::int16_t buffer[160];
    assert(ring.Read(buffer, 160) == 160);
    assert(std::all_of(std::begin(buffer), std::end(buffer), [](auto v) { return v == 0; }));
    assert(!capture.Interrupted());
    input = Input::stalled;
    const auto stop = std::chrono::steady_clock::now();
    capture.Stop();
    assert(std::chrono::steady_clock::now() - stop < 500ms && handles == 0);
}

void TestPulseBoundary(bool mute_first, unsigned old_samples) {
    // A stereo ring exposes both the enhanced and unmodified microphone lanes.
    PcmRingBuffer ring(16000, PcmRingBuffer::Channels::kStereo), tap(16000), wake(16000);
    AudioCapture::Options options;
    options.frames_per_read = 1600;
    AudioCapture capture(options, ring);
    capture.AddTap(tap);
    capture.AddWakeTap(wake);
    capture.SetMicMuted(mute_first);
    pulse_edge = true;
    ready_polls = 0;
    release_read = false;
    frozen = false;
    delivered = 0;
    fragment.fill(12000);
    assert(capture.Start());
    Wait([] { return ready_polls > 0; });
    payload_samples = old_samples;
    // Freeze the next dispatch after a short or multi-frame fragment.
    Wait([] { return frozen.load(); });
    if (!mute_first) capture.SetMicMuted(true);
    capture.SetMicMuted(false);
    ring.KeepLatest(0);
    tap.KeepLatest(0);
    wake.KeepLatest(0);
    const auto previous = ready_polls.load();
    release_read = true;
    Wait([&] { return ready_polls > previous + 2; });
    fragment.fill(0);
    payload_samples = 3200;
    Wait([&] { return ring.Size() >= 3200; });
    capture.Stop();
    assert(!pulse_fragment_held);
    std::array<std::int16_t, 6400> pcm;
    for (auto* output : {&ring, &tap, &wake}) {
        const auto got = output->Read(pcm.data(), pcm.size());
        assert(got >= 1600);
        assert(std::all_of(pcm.begin(), pcm.begin() + got, [](auto value) { return value == 0; }));
    }
    assert(!capture.Interrupted());
    pulse_edge = false;
}

void TestAlsaFragments() {
    PcmRingBuffer ring(16000, PcmRingBuffer::Channels::kStereo);
    AudioCapture::Options options;
    options.backend = AudioCapture::Backend::kAlsa;
    options.alsa_device = "null";
    options.mic_channel = 1;
    AudioCapture capture(options, ring);
    input = Input::fragmented;
    assert(capture.Start());
    Wait([] { return input == Input::stalled; });
    capture.Stop();
    // Only the 32 frames before the xrun are discarded. The raw mic lane
    // must retain every subsequent sample in order, across all short reads.
    std::array<std::int16_t, 4 * 160 * 2> pcm;
    assert(ring.Size() == pcm.size());
    assert(ring.Read(pcm.data(), pcm.size()) == pcm.size());
    for (int i = 0; i < 4 * 160; ++i) assert(pcm[2 * i + 1] == 33 + i);
}

void TestAlsaBoundary(bool mute_first, bool partial = false) {
    PcmRingBuffer ring(16000, PcmRingBuffer::Channels::kStereo);
    AudioCapture::Options options;
    options.backend = AudioCapture::Backend::kAlsa;
    options.alsa_device = "null";
    options.ref_channels = {-1, -1};
    AudioCapture capture(options, ring);
    capture.SetMicMuted(mute_first);
    input = partial ? Input::prefix : Input::speech;
    release_read = false;
    frozen = false;
    freeze_next = !partial;
    assert(capture.Start());
    Wait([] { return frozen.load(); });
    if (!mute_first) capture.SetMicMuted(true);
    capture.SetMicMuted(false);
    input = Input::silence;
    release_read = true;
    Wait([&] { return ring.Size() >= 320; });
    capture.Stop();
    std::array<std::int16_t, 320> pcm;
    assert(ring.Read(pcm.data(), pcm.size()) == pcm.size());
    assert(std::all_of(pcm.begin(), pcm.end(), [](auto value) { return value == 0; }));
}
void TestPulse() {
    PcmRingBuffer ring(16000);
    AudioCapture::Options options;
    AudioCapture capture(options, ring);
    assert(capture.Start());
    Wait([&] { return capture.SamplesCaptured() > 0; });
    std::cout << "pulse-ready" << std::endl;  // parent terminates the private server
    Wait([&] { return capture.Interrupted(); });
    ring.KeepLatest(0);
    std::cout << "pulse-interrupted" << std::endl;  // parent starts the server again
    const auto frames = capture.SamplesCaptured();
    Wait([&] {
        if (capture.Interrupted()) capture.AcknowledgeInterruption();
        return capture.SamplesCaptured() > frames;
    });
    capture.Stop();
    assert(!pulse_fragment_held);
}
}  // namespace

extern "C" int __real_pa_mainloop_iterate(pa_mainloop*, int, int*);
extern "C" int __wrap_pa_mainloop_iterate(pa_mainloop* loop, int block, int* result) {
    assert(!pulse_fragment_held);
    if (pulse_edge) PauseForEdge();
    return __real_pa_mainloop_iterate(loop, block, result);
}
extern "C" int __real_pa_stream_peek(pa_stream*, const void**, size_t*);
extern "C" int __wrap_pa_stream_peek(pa_stream* stream, const void** data, size_t* size) {
    assert(!pulse_fragment_held);
    if (!pulse_edge) {
        const int rc = __real_pa_stream_peek(stream, data, size);
        pulse_fragment_held = rc == 0 && *size != 0;
        return rc;
    }
    ++ready_polls;
    const auto samples = payload_samples.exchange(0);
    *size = samples * sizeof(std::int16_t);
    *data = samples ? fragment.data() : nullptr;
    pulse_fragment_held = samples != 0;
    if (samples && ++delivered == 1) freeze_next = true;
    return 0;
}
extern "C" int __real_pa_stream_drop(pa_stream*);
extern "C" int __wrap_pa_stream_drop(pa_stream* stream) {
    assert(pulse_fragment_held);
    pulse_fragment_held = false;
    return pulse_edge ? 0 : __real_pa_stream_drop(stream);
}

extern "C" int __real_snd_pcm_open(snd_pcm_t**, const char*, snd_pcm_stream_t, int);
extern "C" int __wrap_snd_pcm_open(snd_pcm_t** pcm, const char* name, snd_pcm_stream_t stream, int mode) {
    assert(mode & SND_PCM_NONBLOCK);
    ++opens;
    if (fail_open) return -ENODEV;
    const int rc = __real_snd_pcm_open(pcm, name, stream, mode);
    fragment_index = next_frame = 0;
    if (rc >= 0) assert(handles.fetch_add(1) == 0);
    return rc;
}
extern "C" int __real_snd_pcm_close(snd_pcm_t*);
extern "C" int __wrap_snd_pcm_close(snd_pcm_t* pcm) {
    --handles;
    return __real_snd_pcm_close(pcm);
}
extern "C" snd_pcm_sframes_t __wrap_snd_pcm_readi(snd_pcm_t*, void* data, snd_pcm_uframes_t frames) {
    std::this_thread::sleep_for(1ms);
    ++reads;
    const auto mode = input.load();
    PauseForEdge();
    if (mode == Input::failed) return -ENODEV;
    if (mode == Input::stalled) return -EAGAIN;
    if (mode == Input::prefix) {
        // Change the mute epoch while the next read would complete this period.
        input = Input::speech;
        freeze_next = true;
        frames = 32;
    }
    if (mode == Input::fragmented) {
        constexpr int chunks[] = {32, -EPIPE, 32, -EAGAIN, 0, -EINTR, 64, 64,
                                  96, 64, 128, 32, 23, 41, 96};
        if (fragment_index == std::size(chunks)) {
            input = Input::stalled;
            return -EAGAIN;
        }
        const int count = chunks[fragment_index++];
        if (count <= 0) return count;
        assert(static_cast<unsigned>(count) <= frames);
        auto* pcm = static_cast<std::int16_t*>(data);
        std::fill_n(pcm, 4 * count, 0);
        for (int i = 0; i < count; ++i) pcm[4 * i + 1] = ++next_frame;
        return count;
    }
    std::fill_n(static_cast<std::int16_t*>(data), frames * 4, mode == Input::silence ? 0 : 12000);
    return static_cast<snd_pcm_sframes_t>(frames);
}

int main(int argc, char**) {
    if (argc > 1) {
        TestPulse();
        TestPulseBoundary(true, 800);
        TestPulseBoundary(false, 800);
        TestPulseBoundary(false, 2400);
    } else {
        TestAlsaFragments();
        for (int i = 0; i < 10; ++i) {
            TestAlsa(Input::failed, true);
            TestAlsa(Input::failed, false);
            TestAlsa(Input::stalled, false);
        }
        TestAlsaBoundary(true);
        TestAlsaBoundary(false);
        TestAlsaBoundary(true, true);
        TestAlsaBoundary(false, true);
        TestLocalStall();
    }
    std::cout << "PASS\n";
}
