#include "entities/DiagnosticSensor.h"
#include "entities/SendspinSwitchEntity.h"
#include "entities/ThinkingSoundEntity.h"
#include "protocol/ApiServer.h"
#include "protocol/proto_ids.h"
#include "state/ServerState.h"
#include "api.pb.h"

#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
#include <atomic>
#include <iostream>
#include <stdexcept>
#include <thread>

using namespace lva;
static void Check(bool ok, const char* reason) { if (!ok) throw std::runtime_error(reason); }

// Pick a free loopback port for this process-local emulator.
static sockaddr_in TestAddress() {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    Check(bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0, "ephemeral port");
    socklen_t len=sizeof(addr);
    Check(getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0, "ephemeral address");
    close(fd);
    return addr;
}

struct Peer {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    unsigned configs = 0, rejected = 0, completed = 0, states = 0;
    ::HelloResponse hello;
    ::DeviceInfoResponse info;
    ::ListEntitiesSensorResponse sensor;
    ::SensorStateResponse reading;
    ::DeviceCapabilitiesResponse capabilities;
    unsigned capability_replies = 0;
    explicit Peer(sockaddr_in addr, bool login = true) {
        Check(connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0, "connect");
        timeval timeout{3, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        if (login) {
            Send(proto::kIdAuthenticationRequest, ::AuthenticationRequest{});
            Barrier();
        }
    }
    ~Peer() { if(fd >= 0) close(fd); }
    void Disconnect() { close(fd); fd = -1; }
    void Send(unsigned id, const google::protobuf::MessageLite& msg) {
        auto frame = proto::EncodeFrame(id, msg.SerializeAsString());
        Check(send(fd, frame.data(), frame.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(frame.size()), "send");
    }
    // A pong orders all preceding requests and server writes on this socket.
    std::pair<int,int> Barrier() {
        Send(proto::kIdPingRequest, ::PingRequest{});
        std::vector<std::uint8_t> data;
        std::pair<int,int> counts{};
        for (;;) {
            std::uint8_t buf[4096];
            const auto n = recv(fd, buf, sizeof(buf), 0);
            Check(n > 0, "receive/pong timeout");
            data.insert(data.end(), buf, buf+n);
            proto::InboundFrame frame;
            std::size_t used = 0;
            while (proto::ParseFrame(data,frame,used) == proto::ParseStatus::kOk) {
                if (frame.msg_type_id == proto::kIdPingResponse) return counts;
                if (frame.msg_type_id == proto::kIdHelloResponse)
                    Check(hello.ParseFromArray(frame.payload.data(), frame.payload.size()), "hello parse");
                if (frame.msg_type_id == proto::kIdListEntitiesSensorResponse)
                    Check(sensor.ParseFromArray(frame.payload.data(), frame.payload.size()), "sensor info");
                if (frame.msg_type_id == proto::kIdSensorStateResponse)
                    Check(reading.ParseFromArray(frame.payload.data(), frame.payload.size()), "sensor state");
                if (frame.msg_type_id == proto::kIdDeviceInfoResponse)
                    Check(info.ParseFromArray(frame.payload.data(), frame.payload.size()), "device info parse");
                if (frame.msg_type_id == proto::kIdDeviceCapabilitiesResponse) {
                    Check(capabilities.ParseFromArray(frame.payload.data(), frame.payload.size()), "capabilities parse");
                    ++capability_replies;
                }
                if (frame.msg_type_id == proto::kIdVoiceAssistantAudio) ++counts.first;
                if (frame.msg_type_id == proto::kIdHomeassistantActionRequest) ++counts.second;
                if (frame.msg_type_id == proto::kIdVoiceAssistantConfigurationResponse) {
                    Check(frame.payload.empty(), "foreign configuration disclosed private state");
                    ++configs;
                }
                if (frame.msg_type_id == proto::kIdVoiceAssistantAnnounceFinished) {
                    ::VoiceAssistantAnnounceFinished done;
                    Check(done.ParseFromArray(frame.payload.data(), frame.payload.size()), "receipt parse");
                    if (done.success()) ++completed;
                    else ++rejected;
                }
                if (frame.msg_type_id == proto::kIdSwitchStateResponse) ++states;
                data.erase(data.begin(), data.begin()+used);
            }
        }
    }
    void Voice(bool enabled, unsigned flags = 0) {
        ::SubscribeVoiceAssistantRequest req;
        req.set_subscribe(enabled);
        req.set_flags(flags);
        Send(proto::kIdSubscribeVoiceAssistantRequest, req);
    }
    void ExpectClosed() {
        char buf;
        Check(recv(fd, &buf, 1, 0) == 0, "expected connection to close promptly");
    }
    void Subscribe(bool actions) {
        if(actions) Send(proto::kIdSubscribeHomeassistantServicesRequest, ::SubscribeHomeassistantServicesRequest{});
        Voice(true);
        Barrier();
    }
};

static void CheckCapabilities(const char* backend, bool questions) {
    Check(::DeviceCapabilitiesRequest::descriptor()->options().GetExtension(::id)
              == proto::kIdDeviceCapabilitiesRequest &&
          ::DeviceCapabilitiesResponse::descriptor()->options().GetExtension(::id)
              == proto::kIdDeviceCapabilitiesResponse, "capability message IDs");
    auto addr = TestAddress();
    state::ServerState state;
    state.preferences.voice_backend = backend;
    state.entities.push_back(std::make_unique<entities::DiagnosticSensor>(
        18, "ha_raw_peak", "HA Raw Audio Peak", "%", 2,
        [&] { return state.voice_diagnostics.raw_peak_pct; }));
    proto::ApiServer api(state, {.bind_address="127.0.0.1", .port=ntohs(addr.sin_port)});
    Check(api.Start(), "capabilities API start");
    std::thread loop([&]{api.Run();});
    try {
        Peer client(addr, false);
        client.Send(proto::kIdHelloRequest, ::HelloRequest{});
        client.Send(proto::kIdDeviceInfoRequest, ::DeviceInfoRequest{});
        client.Send(proto::kIdDeviceCapabilitiesRequest, ::DeviceCapabilitiesRequest{});
        client.Barrier();
        Check(client.hello.api_version_major() == 1 && client.hello.api_version_minor() == 15,
              "Native API version");
        Check(client.capability_replies == 0, "capabilities sent before login");
        // Voice, API audio, timers, announce, dual audio, wake prefix, optional questions.
        const unsigned expected = 1 | 4 | 8 | 16 | 64 | 128 | (questions ? 32 : 0);
        Check(client.info.voice_assistant_feature_flags() == expected, "legacy voice flags");
        client.Send(proto::kIdAuthenticationRequest, ::AuthenticationRequest{});
        client.Send(proto::kIdListEntitiesRequest, ::ListEntitiesRequest{});
        client.Send(proto::kIdSubscribeStatesRequest, ::SubscribeStatesRequest{});
        client.Send(proto::kIdDeviceCapabilitiesRequest, ::DeviceCapabilitiesRequest{});
        client.Barrier();
        Check(client.sensor.key() == 18 && client.sensor.disabled_by_default() &&
              client.sensor.entity_category() == ENTITY_CATEGORY_DIAGNOSTIC &&
              client.sensor.unit_of_measurement() == "%" && client.reading.key() == 18 &&
              client.reading.missing_state(), "missing diagnostic was reported as silence");
        Check(client.capability_replies == 1 &&
              client.capabilities.voice_assistant().feature_flags() == expected, "API 1.15 voice flags");
        Check(!client.capabilities.sendspin().feature_flags() && !client.capabilities.wizard().configured(),
              "unsupported pairing or wizard advertised");
    } catch (...) { api.Stop(); loop.join(); throw; }
    api.Stop(); loop.join();
}

static void CheckSwitchDefaults() {
    state::ServerState state;
    using Sound = entities::ThinkingSoundEntity;
    Sound thinking(1, state), wake(2, state, Sound::Cue::Wake);
    entities::SendspinSwitchEntity sendspin(3, [&] { return state.preferences.sendspin_enabled; },
                                           [&](bool enabled) { state.preferences.sendspin_enabled = enabled; });
    auto check = [](entities::Entity& entity, const char* id, bool disabled, bool enabled) {
        ::ListEntitiesSwitchResponse info;
        ::SwitchStateResponse value;
        entity.OnListEntities([&](auto, const auto& message) {
            info = static_cast<const ::ListEntitiesSwitchResponse&>(message);
        });
        entity.OnSubscribeStates([&](auto, const auto& message) {
            value = static_cast<const ::SwitchStateResponse&>(message);
        });
        Check(info.key() == entity.key() && info.object_id() == id &&
              info.disabled_by_default() == disabled && value.key() == entity.key() &&
              value.state() == enabled, id);
    };
    check(thinking, "thinking_sound", true, false);
    check(wake, "wake_sound", false, true);
    check(sendspin, "sendspin", true, true);
    state.preferences.thinking_sound = 1;
    state.preferences.sendspin_enabled = false;
    check(thinking, "thinking_sound", true, true);
    check(sendspin, "sendspin", true, false);
}

int main() {
    CheckSwitchDefaults();
    Check(::ListEntitiesSensorResponse::descriptor()->options().GetExtension(::id)
              == proto::kIdListEntitiesSensorResponse &&
          ::SensorStateResponse::descriptor()->options().GetExtension(::id)
              == proto::kIdSensorStateResponse, "sensor message IDs");
    CheckCapabilities("ha", true);
    CheckCapabilities("local", false);
    auto addr = TestAddress();
    state::ServerState state;
    proto::ApiServer api(state, {.bind_address="127.0.0.1", .port=ntohs(addr.sin_port)});
    Check(api.Start(), "API start");
    std::atomic<int> disconnected{0}, replies{0};
    std::atomic<int> releases{0};
    std::function<bool(bool, bool)> pending;
    bool question = false;
    state.on_voice_unsubscribed = [&]{ ++releases; };
    state.on_client_disconnected = [&]{ ++disconnected; };
    state.handle_voice_message = [&](auto id, const auto& msg) {
        if (id == proto::kIdVoiceAssistantAnnounceRequest) {
            pending = state.announcement_receipt;
            question = static_cast<const ::VoiceAssistantAnnounceRequest&>(msg).start_conversation();
        }
        if (id == proto::kIdVoiceAssistantTimerEventResponse && pending) {
            auto finish = std::move(pending);
            finish(true, question);
        }
        if (id == proto::kIdHomeassistantActionResponse) ++replies;
        if (id == proto::kIdVoiceAssistantEventResponse) {
            ::VoiceAssistantAudio pcm; pcm.set_data("fixture");
            state.broadcast(proto::kIdVoiceAssistantAudio,pcm);
            state.broadcast(proto::kIdSwitchStateResponse, ::SwitchStateResponse{});
            state.broadcast(proto::kIdHomeassistantActionRequest, ::HomeassistantActionRequest{});
        }
        return true;
    };
    std::thread loop([&]{api.Run();});
    try {
        Peer owner(addr), observer(addr);
        owner.Subscribe(false);
        observer.Subscribe(true);
        owner.Send(proto::kIdVoiceAssistantEventResponse, ::VoiceAssistantEventResponse{});
        Check(owner.Barrier() == std::pair{1,0}, "action without subscription");
        owner.Subscribe(true);
        owner.Send(proto::kIdVoiceAssistantEventResponse, ::VoiceAssistantEventResponse{});
        Check(owner.Barrier() == std::pair{1,1}, "owner audio/action");
        observer.Send(proto::kIdVoiceAssistantEventResponse, ::VoiceAssistantEventResponse{});
        observer.Send(proto::kIdHomeassistantActionResponse, ::HomeassistantActionResponse{});
        Check(observer.Barrier() == std::pair{0,0} && replies == 0, "foreign event or reply");
        observer.Send(proto::kIdSubscribeStatesRequest, ::SubscribeStatesRequest{});
        observer.Send(proto::kIdVoiceAssistantConfigurationRequest, ::VoiceAssistantConfigurationRequest{});
        observer.Send(proto::kIdVoiceAssistantAnnounceRequest, ::VoiceAssistantAnnounceRequest{});
        observer.Barrier();
        Check(observer.configs == 1 && observer.rejected == 1 && observer.states > 0,
              "foreground refusal or diagnostic states missing");
        owner.Barrier();
        Check(owner.rejected == 0 && owner.configs == 0, "foreign receipt sent to owner");
        {
            Peer conflict(addr);
            ::VoiceAssistantAnnounceRequest ask;
            ask.set_start_conversation(true);
            conflict.Send(proto::kIdVoiceAssistantAnnounceRequest, ask);
            conflict.ExpectClosed();
            Check(disconnected == 0, "conflict affected the owner");
        }
        ::VoiceAssistantAnnounceRequest ask;
        ask.set_start_conversation(true);
        owner.Send(proto::kIdVoiceAssistantAnnounceRequest, ask);
        owner.Voice(false);
        owner.Voice(true, VOICE_ASSISTANT_SUBSCRIBE_WAKE_WORD_AUDIO);
        owner.Send(proto::kIdVoiceAssistantTimerEventResponse, ::VoiceAssistantTimerEventResponse{});
        owner.Barrier();
        Check(releases == 1 && disconnected == 0 && owner.completed == 1, "same-peer resubscription");
        owner.Send(proto::kIdVoiceAssistantAnnounceRequest, ::VoiceAssistantAnnounceRequest{});
        owner.Voice(false);
        owner.Barrier();
        observer.Subscribe(true);
        observer.Send(proto::kIdVoiceAssistantTimerEventResponse, ::VoiceAssistantTimerEventResponse{});
        observer.Barrier();
        owner.Barrier();
        Check(owner.completed == 2 && observer.completed == 0, "receipt followed replacement owner");
        observer.Voice(false);
        observer.Barrier();
        owner.Subscribe(true);
        owner.Send(proto::kIdHomeassistantActionResponse, ::HomeassistantActionResponse{});
        Check(owner.Barrier() == std::pair{0,0} && replies == 1, "owner reply");
        observer.Disconnect();
        Peer diagnostic(addr);
        owner.Send(proto::kIdVoiceAssistantEventResponse, ::VoiceAssistantEventResponse{});
        Check(owner.Barrier() == std::pair{1,1} && disconnected == 0, "observer disconnect");
        // A restarted HA may log in before the kernel reports the old socket dead.
        Peer early(addr), cancelled(addr);
        early.Subscribe(true);
        cancelled.Subscribe(true);
        cancelled.Voice(false);
        cancelled.Barrier();
        Check(early.Barrier() == std::pair{0,0}, "overlap stole voice subscription");
        owner.Disconnect();
        for (int i=0; disconnected == 0 && i<100; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        Check(disconnected == 1, "owner disconnect masked by observer");
        early.ExpectClosed();
        Check(cancelled.Barrier() == std::pair{0,0}, "cancelled subscriber disconnected");
        Peer reconnect(addr);
        reconnect.Subscribe(true);
        reconnect.Send(proto::kIdVoiceAssistantEventResponse, ::VoiceAssistantEventResponse{});
        Check(reconnect.Barrier() == std::pair{1,1} && diagnostic.Barrier() == std::pair{0,0}, "fresh owner");
        for (bool close_socket : {false, true}) {
            Peer waiting(addr);
            waiting.Subscribe(true);
            waiting.Barrier();
            reconnect.Voice(false);
            reconnect.Barrier();
            if (close_socket) reconnect.Disconnect();
            waiting.ExpectClosed();
            Check(disconnected == 1 && diagnostic.Barrier() == std::pair{0,0} &&
                  cancelled.Barrier() == std::pair{0,0}, "graceful release affected other clients");
            if (!close_socket) {
                reconnect.Subscribe(true);
                reconnect.Barrier();
            }
        }
        Peer restored(addr);
        restored.Subscribe(true);
        restored.Send(proto::kIdVoiceAssistantEventResponse, ::VoiceAssistantEventResponse{});
        Check(restored.Barrier() == std::pair{1,1}, "reconnect after unsubscribe");
    } catch (...) { api.Stop(); loop.join(); throw; }
    api.Stop(); loop.join();
    std::cout << "PASS single PCM/action recipient, bound replies, owner disconnect and reconnect\n";
}
