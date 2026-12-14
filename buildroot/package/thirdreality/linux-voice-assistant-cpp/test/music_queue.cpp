#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include <sys/socket.h>
#include <unistd.h>

#include "api.pb.h"
#include "audio/LibMpvPlayer.h"
#include "audio/WavFile.h"
#include "entities/MediaPlayerEntity.h"
#include "protocol/Connection.h"
#include "state/ServerState.h"
#include "sendspin/SendspinHub.h"

using namespace lva;
using namespace std::chrono_literals;

namespace {
void Check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

struct Queue {
    audio::LibMpvPlayer output{{.audio_device = "null"}};
    audio::LibMpvPlayer announcement{{.audio_device = "null"}};
    state::ServerState state;
    entities::MediaPlayerEntity media{42, state, &output, &announcement, nullptr};
    std::filesystem::path dir = std::filesystem::temp_directory_path() / ("lva-queue-" + std::to_string(getpid()));
    std::string a = (dir / "a.wav").string(), b = (dir / "b.wav").string();
    std::vector<audio::PlayerState> changes;

    Queue() {
        std::filesystem::create_directories(dir);
        Check(audio::WriteWavS16Mono(a, std::vector<std::int16_t>(48000), 16000) &&
              audio::WriteWavS16Mono(b, std::vector<std::int16_t>(4800), 16000), "WAV fixtures");
        output.SetGain(.1);
        announcement.SetGain(.1);
        output.SetStateChangedCallback([this](auto state) { changes.push_back(state); });
    }
    ~Queue() {
        output.SetStateChangedCallback({});
        std::filesystem::remove_all(dir);
    }
    void Pump() {
        output.DrainEvents();
        output.PollDrain();
        announcement.DrainEvents();
        announcement.PollDrain();
    }
    template<typename Predicate>
    void Wait(Predicate until, const char* error) {
        const auto deadline = std::chrono::steady_clock::now() + 12s;
        while (!until() && std::chrono::steady_clock::now() < deadline) {
            Pump();
            std::this_thread::sleep_for(5ms);
        }
        Check(until(), error);
    }
    void Command(const std::string& url, bool append, bool ann = false) {
        MediaPlayerCommandRequest cmd;
        cmd.set_key(42);
        cmd.set_has_media_url(true);
        cmd.set_media_url(url);
        cmd.set_has_announcement(ann);
        cmd.set_announcement(ann);
        if (append) {
            cmd.set_has_command(true);
            cmd.set_command(MEDIA_PLAYER_COMMAND_ENQUEUE);
        }
        media.OnCommand(cmd, proto::kIdMediaPlayerCommandRequest, [](auto, const auto&) {});
    }
    MediaPlayerState Transport(MediaPlayerCommand command) {
        MediaPlayerCommandRequest cmd;
        cmd.set_key(42);
        cmd.set_has_command(true);
        cmd.set_command(command);
        MediaPlayerState result = MEDIA_PLAYER_STATE_NONE;
        media.OnCommand(cmd, proto::kIdMediaPlayerCommandRequest, [&](auto type, const auto& message) {
            if (type == proto::kIdMediaPlayerStateResponse) {
                result = static_cast<const MediaPlayerStateResponse&>(message).state();
            }
        });
        return result;
    }
    unsigned TrackStarts() const {
        return std::count(changes.begin(), changes.end(), audio::PlayerState::kPlaying);
    }
};

void CheckCapabilities(Queue& q) {
    int fd[2];
    Check(socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0, "socketpair");
    proto::Connection connection(fd[0], -1, q.state, "queue-test");
    const auto frame = proto::EncodeFrame(proto::kIdHelloRequest, std::string_view{});
    Check(write(fd[1], frame.data(), frame.size()) == static_cast<ssize_t>(frame.size()), "hello write");
    Check(connection.OnReadable() && connection.OnWritable(), "hello dispatch");
    std::array<std::uint8_t, 1024> response{};
    const auto count = recv(fd[1], response.data(), response.size(), MSG_DONTWAIT);
    close(fd[1]);
    proto::InboundFrame parsed;
    std::size_t used{};
    Check(count > 0 && proto::ParseFrame({response.data(), static_cast<size_t>(count)}, parsed, used)
          == proto::ParseStatus::kOk && parsed.msg_type_id == proto::kIdHelloResponse, "hello response");
    HelloResponse hello;
    Check(hello.ParseFromArray(parsed.payload.data(), parsed.payload.size()) &&
          hello.api_version_major() == 1 && hello.api_version_minor() >= 11, "media feature API version");
    q.media.OnListEntities([&hello](auto type, const auto& message) {
        const auto& info = static_cast<const ListEntitiesMediaPlayerResponse&>(message);
        const unsigned legacy = 1 | 4 | 8 | 512 | 4096 | 16384 | 131072 | 1048576;
        Check(type == proto::kIdListEntitiesMediaPlayerResponse && info.supports_pause() &&
              info.feature_flags() == (legacy | (1u << 21)), "media feature flags");
        std::printf("native_api=%u.%u media_flags=%u\n", hello.api_version_major(),
                    hello.api_version_minor(), info.feature_flags());
    });
}
}  // namespace

int main() {
    Queue q;
    CheckCapabilities(q);
    q.Command(q.a, true);
    q.Wait([&] { return q.output.State() == audio::PlayerState::kPlaying; }, "idle append did not start A");
    q.Transport(MEDIA_PLAYER_COMMAND_PAUSE);
    q.Command(q.b, true);
    Check(q.output.State() == audio::PlayerState::kPaused, "append unpaused the current song");
    q.Transport(MEDIA_PLAYER_COMMAND_PLAY);
    const auto plays = q.TrackStarts();
    q.Command("sendspin://example", true);
    q.Command(q.b, true, true);
    Check(q.announcement.State() == audio::PlayerState::kIdle, "append entered the announcement path");
    q.Command(q.b, false, true);
    q.Wait([&] { return q.announcement.State() == audio::PlayerState::kPlaying; }, "ordinary announcement");
    Check(q.Transport(MEDIA_PLAYER_COMMAND_STOP) == MEDIA_PLAYER_STATE_PLAYING &&
          q.announcement.State() == audio::PlayerState::kIdle && q.output.State() == audio::PlayerState::kPlaying,
          "stopping the announcement incorrectly stopped or hid the background playlist");
    const auto before = std::chrono::steady_clock::now();
    q.Wait([&] { return q.TrackStarts() > plays; }, "appended song B did not start");
    Check(std::chrono::steady_clock::now() - before > 500ms, "B cut off A");
    q.Wait([&] { return q.output.State() == audio::PlayerState::kIdle; }, "B did not finish");
    Check(q.TrackStarts() == plays + 1, "unexpected entries after A and B");

    q.Command(q.a, false);
    q.Wait([&] { return q.output.State() == audio::PlayerState::kPlaying; }, "replace setup");
    q.Command(q.a, true);
    const auto old = q.TrackStarts();
    q.Command(q.b, false);
    q.Wait([&] { return q.output.State() == audio::PlayerState::kIdle; }, "replacement did not finish");
    Check(q.TrackStarts() == old + 1, "replace retained an old entry");
    q.Command(q.a, false);
    q.Command(q.b, true);
    q.Transport(MEDIA_PLAYER_COMMAND_STOP);
    q.Pump();
    Check(q.output.State() == audio::PlayerState::kIdle, "stop did not clear music");
    const auto stopped = q.TrackStarts();
    q.Command(q.b, true);
    q.Wait([&] { return q.output.State() == audio::PlayerState::kIdle; }, "post-stop append did not finish");
    Check(q.TrackStarts() == stopped + 1, "stop retained an old entry");
    // Group controller is present but its audio stream is inactive, as while
    // connecting or paused. The entity still routes group transport to it.
    sendspin::SendspinHub group({}, {});
    q.media.SetSendspin(&group);
    q.Command("sendspin://current", false);
    q.Command(q.a, true);
    Check(q.output.State() == audio::PlayerState::kIdle, "append took over a connecting group");
    q.media.OnSendspinActiveChanged(true);
    q.media.OnSendspinActiveChanged(false);
    q.Command(q.a, true);
    Check(q.output.State() == audio::PlayerState::kIdle, "append took over a paused group");
    q.Command(q.a, false);  // Explicit selection gives the local queue back to mpv.
    q.Wait([&] { return q.output.State() == audio::PlayerState::kPlaying; }, "local source selection");
    const auto local_starts = q.TrackStarts();
    q.Command(q.b, true);
    q.Wait([&] { return q.TrackStarts() > local_starts; }, "local enqueue still routed to the group");
    q.Transport(MEDIA_PLAYER_COMMAND_STOP);
    q.media.SetSendspin(nullptr);
    std::puts("PASS: native HA capabilities, mpv null-output queue operations, and inactive group ownership.");
}
