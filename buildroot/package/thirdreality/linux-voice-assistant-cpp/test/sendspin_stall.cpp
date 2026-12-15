// Exercise the same private PulseAudio sink in an isolated process.
#define SendspinHub StallTestHub
#include "../src/sendspin/SendspinHub.cpp"
#undef SendspinHub
#include <filesystem>
#include <stdexcept>

static void CheckPauseState() {
    ::sendspin::TrackMetadata track{};
    if (!lva::sendspin::EmptyTrack(track)) throw std::runtime_error("empty queue not recognized");
    track.title = "Title only";
    if (lva::sendspin::EmptyTrack(track)) throw std::runtime_error("title-only item cleared");
    track.title.reset();
    track.progress = ::sendspin::MetadataProgressObject{1500, 19000, 0};
    if (lva::sendspin::EmptyTrack(track)) throw std::runtime_error("frozen position cleared");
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
    lva::sendspin::GroupSession group;
    for (int n = 1; n <= 10000; ++n) {
        group.Observe(true);
        group.playing = group.reactivate_pending = true;
        group.Observe(false);
        group.Observe(false);
        if (group.playing || group.reactivate_pending || group.disconnects != static_cast<unsigned>(n))
            throw std::runtime_error("stale group state or double-counted loss");
    }
    std::puts("PASS 10000 simulated group disconnects and reconnects");
    // An unavailable local socket gives deterministic zero writable frames.
    const bool live = argc >= 2;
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
        if (argc == 3) {
            const std::filesystem::path dir(argv[2]);
            auto signal = [&](std::string name) { std::ofstream(dir / name).put('1'); };
            auto wait = [&](std::string name) {
                for (int i = 0; i < 500; ++i) {
                    if (std::filesystem::exists(dir / name)) return;
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                }
                throw std::runtime_error("timed out waiting for " + name);
            };
            for (int i = 0; i < 3; ++i) {
                const auto suffix = std::to_string(i);
                signal("ready" + suffix);
                wait("offline" + suffix);
                const auto stalls = sink.Stalls();
                for (int attempt = 0; attempt < 25 && sink.Stalls() == stalls; ++attempt) call();
                if (sink.Stalls() == stalls) throw std::runtime_error("missing output stall");
                signal("retry" + suffix);
                wait("online" + suffix);
                const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
                while (!call() || drop) {
                    if (std::chrono::steady_clock::now() >= until)
                        throw std::runtime_error("sink failed to reconnect");
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
            }
            if (sink.Stalls() < 3) throw std::runtime_error("missing stall after successful writes");
            std::puts("PASS three PulseAudio restarts with the same active sink");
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
    if (sink.Stalls() != 1) throw std::runtime_error("wrong output stall count");
    call(); call(); call(); call();
    info.sample_rate = format.sample_rate = 48000;
    sink.Open(info);
    if (call() || drop) throw std::runtime_error("new format retained stale write streak");
    sink.Close();
    std::puts("PASS two five-deadline recoveries and format reset");
}
