// Run with script/tests/run_capture_recovery.py (QEMU, ALSA null and a private PulseAudio server).
#include "audio/AudioCapture.h"
#include "audio/ISpeechToText.h"
#include "satellite/LocalStt.h"

#include <alsa/asoundlib.h>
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
enum class Input { silence, speech, failed, stalled };
std::atomic<Input> input{Input::silence};
std::atomic<bool> fail_open{false};
std::atomic<int> opens{0}, handles{0}, reads{0};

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
    std::atomic<bool> muted{false};
    capture.SetMicMuteSource(&muted);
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
    muted = true;
    const auto before_read = reads.load();
    capture.AcknowledgeInterruption();
    Wait([&] { return reads.load() > before_read + 3; });
    assert(ring.Size() == 0 && opens == attempts + 1 && handles == 1);
    muted = false;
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
}
}  // namespace

extern "C" int __real_snd_pcm_open(snd_pcm_t**, const char*, snd_pcm_stream_t, int);
extern "C" int __wrap_snd_pcm_open(snd_pcm_t** pcm, const char* name, snd_pcm_stream_t stream, int mode) {
    assert(mode & SND_PCM_NONBLOCK);
    ++opens;
    if (fail_open) return -ENODEV;
    const int rc = __real_snd_pcm_open(pcm, name, stream, mode);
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
    if (mode == Input::failed) return -ENODEV;
    if (mode == Input::stalled) return -EAGAIN;
    std::fill_n(static_cast<std::int16_t*>(data), frames * 4, mode == Input::silence ? 0 : 12000);
    return static_cast<snd_pcm_sframes_t>(frames);
}

int main(int argc, char**) {
    if (argc > 1) {
        TestPulse();
    } else {
        for (int i = 0; i < 10; ++i) {
            TestAlsa(Input::failed, true);
            TestAlsa(Input::failed, false);
            TestAlsa(Input::stalled, false);
        }
        TestLocalStall();
    }
    std::cout << "PASS\n";
}
