// Exercise the same private PulseAudio sink in an isolated process.
#define SendspinHub StallTestHub
#include "../src/sendspin/SendspinHub.cpp"
#undef SendspinHub
#include <stdexcept>

static void CheckPauseState() {
    lva::sendspin::PauseState state;
    state.StreamEnded(10);
    if (state.Paused()) throw std::runtime_error("ordinary end reported as pause");
    state.Requested(100);
    if (state.Paused()) throw std::runtime_error("pause before stream stopped");
    state.StreamEnded(250'000);
    if (!state.Paused()) throw std::runtime_error("pause lost at stream end");
    state.Reset();
    if (state.Paused()) throw std::runtime_error("pause survived a reset");
    state.Requested(300'000);
    state.Reset();
    state.StreamEnded(400'000);
    if (state.Paused()) throw std::runtime_error("superseded pause retained");
    state.Requested(500'000);
    state.StreamEnded(6'000'000);
    if (state.Paused()) throw std::runtime_error("old pause affected a later stop");
    std::puts("PASS Sendspin pause, ordinary end, reset and expired request");
}

int main(int argc, char** argv) {
    CheckPauseState();
    // An unavailable local socket gives deterministic zero writable frames.
    const bool live = argc == 2;
    setenv("PULSE_SERVER", live ? argv[1] : "unix:/dev/null/lva-test", 1);
    lva::sendspin::PulseSink sink;
    if (!sink.ok()) throw std::runtime_error("PA loop could not be created");
    ::sendspin::PlayerStreamInfo info{};
    info.sample_rate = 16000;
    info.channels = 1;
    ::sendspin::AudioFormat format{};
    format.sample_rate = 16000;
    format.channels = 1;
    std::array<std::uint8_t, 320> pcm{};
    pa_usec_t latency;
    bool drop;
    auto call = [&] { return sink.Write(pcm, format, 2, &latency, &drop); };
    sink.Open(info);
    if (live) {
        std::vector<std::uint8_t> large(262144);
        for (const auto rate : {16000, 48000}) {
            format.sample_rate = rate;
            bool progressed = false;
            for (int i = 0; i < 120 && !progressed; ++i) {
                const auto n = sink.Write(large, format, 20, &latency, &drop);
                if (n && !drop) {
                    if (n >= large.size() || n % 2) throw std::runtime_error("expected partial frame-aligned write");
                    progressed = true;
                }
            }
            if (!progressed) throw std::runtime_error("no write progress after format change");
        }
        sink.Close();
        std::puts("PASS live null sink accepted partial writes before and after the format drain");
        return 0;
    }
    for (int cycle = 0; cycle < 2; ++cycle) {
        for (int i = 1; i <= 5; ++i) {
            const auto n = call();
            if (drop != (i == 5) || n != (drop ? pcm.size() : 0))
                throw std::runtime_error("each expired write must count once");
        }
    }
    call(); call(); call(); call();
    info.sample_rate = format.sample_rate = 48000;
    sink.Open(info);
    if (call() || drop) throw std::runtime_error("new format retained stale write streak");
    sink.Close();
    std::puts("PASS two five-deadline recoveries and format reset");
}
