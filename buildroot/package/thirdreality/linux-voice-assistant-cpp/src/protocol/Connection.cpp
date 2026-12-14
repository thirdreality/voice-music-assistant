#include "protocol/Connection.h"

#include <errno.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <utility>

#include "entities/Entity.h"
#include "protocol/MessageRegistry.h"
#include "tr/TimeZoneSync.h"
#include "tr/TimeSync.h"
#include "state/ServerState.h"
#include "util/Log.h"

#include "api.pb.h"

namespace lva::proto {

namespace {

constexpr const char* kTag = "conn";

constexpr std::uint32_t kApiVersionMajor = 1;
constexpr std::uint32_t kApiVersionMinor = 15;  // DeviceCapabilities RPC.

constexpr std::size_t kMaxReadBufferBytes = 1u * 1024u * 1024u;
constexpr std::size_t kMaxWriteBufferBytes = 512u * 1024u;

constexpr std::size_t kReadChunkBytes = 4096;
constexpr std::chrono::minutes kTimeRetryIntervals[] = {
    std::chrono::minutes(1), std::chrono::minutes(5), std::chrono::minutes(15)};
constexpr auto kTimeRefreshInterval = std::chrono::hours(1);
constexpr auto kMaxTimeResponseAge = std::chrono::seconds(5);

// aioesphomeapi VoiceAssistantFeature. Older clients read DeviceInfo while
// API 1.15 clients can also request DeviceCapabilities. Keep both in sync.
std::uint32_t VoiceFeatureFlags(const state::ServerState& state) {
    constexpr std::uint32_t kVoiceAssistant = 1u << 0;
    constexpr std::uint32_t kApiAudio = 1u << 2;
    constexpr std::uint32_t kTimers = 1u << 3;
    constexpr std::uint32_t kAnnounce = 1u << 4;
    constexpr std::uint32_t kStartConversation = 1u << 5;
    constexpr std::uint32_t kMultiChannelAudio = 1u << 6;
    constexpr std::uint32_t kWakeWordAudio = 1u << 7;
    return kVoiceAssistant | kApiAudio | kTimers | kAnnounce |
           kMultiChannelAudio | kWakeWordAudio |
           (state.AllowsHaQuestionAudio() ? kStartConversation : 0u);
}

}  // namespace

Connection::Connection(int fd, int epoll_fd,
                       lva::state::ServerState& state,
                       std::string peer_label)
    : fd_(fd), epoll_fd_(epoll_fd), state_(state), peer_label_(std::move(peer_label)) {
    LVA_LOGI(kTag, "[%s] connected (fd=%d)", peer_label_.c_str(), fd_);
}

Connection::~Connection() {
    Close();
}

void Connection::OnVoiceOwnerLost() {
    // No negative acknowledgement exists for a voice subscription. Make a
    // blocked client reconnect and explicitly request voice on a new socket.
    // Never promote an observer or replay audio from the previous session.
    if (!voice_subscription_blocked_ || closed_) return;
    closed_ = true;
    ::shutdown(fd_, SHUT_RDWR);
}

void Connection::Close() {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
    closed_ = true;
}

bool Connection::OnReadable() {
    if (closed_) return false;

    const std::size_t old_size = read_buf_.size();
    if (old_size + kReadChunkBytes > kMaxReadBufferBytes) {
        LVA_LOGE(kTag, "[%s] read buffer overflow (%zu bytes), closing",
                 peer_label_.c_str(), old_size);
        return false;
    }
    read_buf_.resize(old_size + kReadChunkBytes);

    const ssize_t n = ::recv(fd_, read_buf_.data() + old_size,
                             kReadChunkBytes, 0);
    if (n == 0) {
        LVA_LOGI(kTag, "[%s] peer closed", peer_label_.c_str());
        read_buf_.resize(old_size);
        return false;
    }
    if (n < 0) {
        if (errno == EINTR) {
            read_buf_.resize(old_size);
            return true;  // try again later
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            read_buf_.resize(old_size);
            return true;
        }
        LVA_LOGE(kTag, "[%s] recv failed: %s", peer_label_.c_str(),
                 std::strerror(errno));
        return false;
    }
    read_buf_.resize(old_size + static_cast<std::size_t>(n));

    return ProcessBuffer();
}

bool Connection::ProcessBuffer() {
    while (!read_buf_.empty()) {
        InboundFrame frame;
        std::size_t consumed = 0;
        const ParseStatus status =
            ParseFrame(std::span<const std::uint8_t>(read_buf_.data(),
                                                     read_buf_.size()),
                       frame, consumed);
        if (status == ParseStatus::kNeedMore) {
            return true;  // wait for more bytes
        }
        if (status != ParseStatus::kOk) {
            LVA_LOGE(kTag, "[%s] frame parse failed (%d), closing",
                     peer_label_.c_str(), static_cast<int>(status));
            return false;
        }

        if (consumed >= read_buf_.size()) {
            read_buf_.clear();
        } else {
            read_buf_.erase(read_buf_.begin(),
                            read_buf_.begin() + static_cast<std::ptrdiff_t>(consumed));
        }

        if (!DispatchFrame(frame)) {
            return false;
        }
        if (closed_) {
            return false;
        }
    }
    return true;
}

void Connection::PollTimeSync(std::chrono::steady_clock::time_point now) {
    if (closed_ || !authenticated_ || now < next_time_request_) return;
    next_time_request_ = now + kTimeRetryIntervals[time_retry_step_];
    if (time_retry_step_ + 1 < std::size(kTimeRetryIntervals)) ++time_retry_step_;
    time_request_started_.reset();
    ::GetTimeRequest request;
    if (Send(request)) time_request_started_ = now;
}

bool Connection::DispatchFrame(const InboundFrame& frame) {
    LVA_LOGD(kTag, "[%s] <- type=%u (%.*s) len=%zu",
             peer_label_.c_str(), frame.msg_type_id,
             static_cast<int>(MessageName(frame.msg_type_id).size()),
             MessageName(frame.msg_type_id).data(),
             frame.payload.size());

    switch (frame.msg_type_id) {
        case kIdHelloRequest: {
            ::HelloRequest req;
            if (!req.ParseFromArray(frame.payload.data(),
                                    static_cast<int>(frame.payload.size()))) {
                LVA_LOGE(kTag, "[%s] HelloRequest parse failed",
                         peer_label_.c_str());
                return false;
            }
            ::HelloResponse resp;
            resp.set_api_version_major(kApiVersionMajor);
            resp.set_api_version_minor(kApiVersionMinor);
            resp.set_name(state_.name);
            return Send(resp);
        }

        case kIdAuthenticationRequest: {
            ::AuthenticationResponse resp;
            const bool ok = Send(resp);
            if (ok) {
                authenticated_ = true;
                PollTimeSync();

                const auto sink = MakeSink();
                for (const auto& entity : state_.entities) {
                    entity->OnSubscribeStates(sink);
                }
            }
            if (ok && state_.on_client_authenticated) {
                state_.on_client_authenticated();
            }
            return ok;
        }

        case kIdGetTimeResponse: {
            // Only consume a fresh response to this connection's request.
            // Unsolicited, duplicate or delayed timestamps cannot set the clock.
            if (!authenticated_ || !time_request_started_) return true;
            const auto now = std::chrono::steady_clock::now();
            const auto age = now - *time_request_started_;
            time_request_started_.reset();
            if (age < std::chrono::steady_clock::duration::zero() || age > kMaxTimeResponseAge) {
                LVA_LOGW(kTag, "[%s] ignoring stale HA time response", peer_label_.c_str());
                return true;
            }
            ::GetTimeResponse gtr;
            if (!gtr.ParseFromArray(
                    frame.payload.data(),
                    static_cast<int>(frame.payload.size()))) {
                LVA_LOGE(kTag, "[%s] GetTimeResponse parse failed",
                         peer_label_.c_str());
                return false;
            }
            const std::string tz = gtr.timezone();
            LVA_LOGD(kTag, "[%s] HA timezone=%s epoch=%u",
                     peer_label_.c_str(),
                     tz.empty() ? "(empty)" : tz.c_str(),
                     gtr.epoch_seconds());
            if (!tz.empty()) {
                lva::tr::ApplyTimezone(tz);
            }
            const auto result = lva::tr::ApplyHaTime(gtr.epoch_seconds());
            if (result != lva::tr::TimeSyncResult::Invalid &&
                result != lva::tr::TimeSyncResult::Failed) {
                time_retry_step_ = 0;
                next_time_request_ = now + kTimeRefreshInterval;
            }
            return true;
        }

        case kIdPingRequest: {
            ::PingResponse resp;
            return Send(resp);
        }

        case kIdDisconnectRequest: {
            ::DisconnectResponse resp;
            (void)Send(resp);
            LVA_LOGI(kTag, "[%s] disconnect requested", peer_label_.c_str());
            closed_ = true;
            return true;
        }

        case kIdDeviceInfoRequest: {
            ::DeviceInfoResponse resp;
#if defined(__GNUC__)
#  pragma GCC diagnostic push
#  pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
            resp.set_uses_password(false);
#if defined(__GNUC__)
#  pragma GCC diagnostic pop
#endif
            resp.set_name(state_.name);
            resp.set_friendly_name(
                state_.friendly_name.empty() ? state_.name
                                             : state_.friendly_name);
            if (!state_.mac_address.empty()) {
                resp.set_mac_address(state_.mac_address);
            }
            resp.set_project_name("ThirdReality.Linux Voice Assistant (C++)");
            resp.set_project_version(state_.version);
            resp.set_esphome_version(state_.esphome_version);
            resp.set_manufacturer("ThirdReality");
            resp.set_model("Linux Voice Assistant");

            resp.set_voice_assistant_feature_flags(VoiceFeatureFlags(state_));
            return Send(resp);
        }

        case kIdDeviceCapabilitiesRequest: {
            if (!authenticated_) return true;
            ::DeviceCapabilitiesResponse resp;
            resp.mutable_voice_assistant()->set_feature_flags(VoiceFeatureFlags(state_));
            // Sendspin playback alone does not provide encrypted pairing tokens.
            return Send(resp);
        }

        case kIdListEntitiesRequest: {
            const auto sink = MakeSink();
            for (const auto& entity : state_.entities) {
                entity->OnListEntities(sink);
            }
            ::ListEntitiesDoneResponse done;
            return Send(done);
        }

        case kIdSubscribeStatesRequest:
        case kIdSubscribeHomeAssistantStatesRequest: {
            const auto sink = MakeSink();
            for (const auto& entity : state_.entities) {
                entity->OnSubscribeStates(sink);
            }
            return true;
        }

        case kIdSwitchCommandRequest: {
            ::SwitchCommandRequest cmd;
            if (!cmd.ParseFromArray(
                    frame.payload.data(),
                    static_cast<int>(frame.payload.size()))) {
                LVA_LOGE(kTag, "[%s] SwitchCommandRequest parse failed",
                         peer_label_.c_str());
                return false;
            }
            const auto sink = MakeSink();
            for (const auto& entity : state_.entities) {
                entity->OnCommand(cmd, kIdSwitchCommandRequest, sink);
            }
            return true;
        }

        case kIdButtonCommandRequest: {
            ::ButtonCommandRequest cmd;
            if (!cmd.ParseFromArray(
                    frame.payload.data(),
                    static_cast<int>(frame.payload.size()))) {
                LVA_LOGE(kTag, "[%s] ButtonCommandRequest parse failed",
                         peer_label_.c_str());
                return false;
            }
            const auto sink = MakeSink();
            for (const auto& entity : state_.entities) {
                entity->OnCommand(cmd, kIdButtonCommandRequest, sink);
            }
            return true;
        }

        case kIdNumberCommandRequest: {
            ::NumberCommandRequest cmd;
            if (!cmd.ParseFromArray(
                    frame.payload.data(),
                    static_cast<int>(frame.payload.size()))) {
                LVA_LOGE(kTag, "[%s] NumberCommandRequest parse failed",
                         peer_label_.c_str());
                return false;
            }
            const auto sink = MakeSink();
            for (const auto& entity : state_.entities) {
                entity->OnCommand(cmd, kIdNumberCommandRequest, sink);
            }
            return true;
        }

        case kIdSelectCommandRequest: {
            ::SelectCommandRequest cmd;
            if (!cmd.ParseFromArray(
                    frame.payload.data(),
                    static_cast<int>(frame.payload.size()))) {
                LVA_LOGE(kTag, "[%s] SelectCommandRequest parse failed",
                         peer_label_.c_str());
                return false;
            }
            const auto sink = MakeSink();
            for (const auto& entity : state_.entities) {
                entity->OnCommand(cmd, kIdSelectCommandRequest, sink);
            }
            return true;
        }

        case kIdMediaPlayerCommandRequest: {
            ::MediaPlayerCommandRequest cmd;
            if (!cmd.ParseFromArray(
                    frame.payload.data(),
                    static_cast<int>(frame.payload.size()))) {
                LVA_LOGE(kTag, "[%s] MediaPlayerCommandRequest parse failed",
                         peer_label_.c_str());
                return false;
            }
            const auto sink = MakeSink();
            for (const auto& entity : state_.entities) {
                entity->OnCommand(cmd, kIdMediaPlayerCommandRequest, sink);
            }
            return true;
        }

        case kIdUpdateCommandRequest: {
            ::UpdateCommandRequest cmd;
            if (!cmd.ParseFromArray(
                    frame.payload.data(),
                    static_cast<int>(frame.payload.size()))) {
                LVA_LOGE(kTag, "[%s] UpdateCommandRequest parse failed",
                         peer_label_.c_str());
                return false;
            }
            const auto sink = MakeSink();
            for (const auto& entity : state_.entities) {
                entity->OnCommand(cmd, kIdUpdateCommandRequest, sink);
            }
            return true;
        }

        case kIdSubscribeHomeassistantServicesRequest: {
            if (authenticated_) {
                actions_subscribed_ = true;
                state_.FlushPendingNotifications();
            }
            return true;
        }
        case kIdSubscribeVoiceAssistantRequest: {
            ::SubscribeVoiceAssistantRequest m;
            if (!m.ParseFromArray(frame.payload.data(),
                                  static_cast<int>(frame.payload.size()))) {
                LVA_LOGE(kTag, "[%s] SubscribeVoiceAssistantRequest parse failed",
                         peer_label_.c_str());
                return false;
            }
            LVA_LOGI(kTag, "[%s] VoiceAssistant subscribe=%d flags=%u",
                     peer_label_.c_str(), m.subscribe() ? 1 : 0,
                     m.flags());
            if (!authenticated_) return true;
            voice_subscription_blocked_ = m.subscribe() && state_.voice_owner_fd != -1 &&
                                          state_.voice_owner_fd != fd_;
            if (voice_subscription_blocked_) return true;
            if (!m.subscribe() && state_.voice_owner_fd != fd_) return true;
            const bool wake_audio = m.subscribe() &&
                (m.flags() & ::VOICE_ASSISTANT_SUBSCRIBE_WAKE_WORD_AUDIO) != 0;
            if (voice_subscribed_ != m.subscribe() || wake_word_audio_requested_ != wake_audio)
                ++state_.voice_subscription_revision;
            voice_subscribed_ = m.subscribe();
            wake_word_audio_requested_ = wake_audio;
            state_.voice_owner_fd = voice_subscribed_ ? fd_ : -1;
            if (voice_subscribed_) {
                state_.voice_release_deadline.reset();
                state_.announcement_receipt = [peer = weak_from_this()](bool success, bool question) {
                    auto connection = peer.lock();
                    if (!connection || connection->closed()) return false;
                    const bool still_owner = connection->voice_subscribed_ &&
                        connection->state_.voice_owner_fd == connection->fd_;
                    if (!still_owner && question) {
                        // The old Core caller is still in _do_announce. A
                        // failure receipt alone would leave its answer pending.
                        connection->FailWrite();
                        return false;
                    }
                    ::VoiceAssistantAnnounceFinished done;
                    done.set_success(success);
                    return connection->Send(done) && still_owner;
                };
                state_.FlushPendingNotifications();
            } else {
                state_.announcement_receipt = {};
                // HA may immediately resubscribe to change its audio flags.
                state_.voice_release_deadline = std::chrono::steady_clock::now() +
                                                std::chrono::milliseconds(500);
                if (state_.on_voice_unsubscribed) state_.on_voice_unsubscribed();
            }
            return true;
        }
        case kIdVoiceAssistantResponse: {
            if (state_.voice_owner_fd != fd_) return true;
            ::VoiceAssistantResponse m;
            if (!m.ParseFromArray(frame.payload.data(),
                                  static_cast<int>(frame.payload.size()))) {
                LVA_LOGE(kTag, "[%s] VoiceAssistantResponse parse failed",
                         peer_label_.c_str());
                return false;
            }
            if (state_.handle_voice_message) {
                state_.handle_voice_message(kIdVoiceAssistantResponse, m);
            }
            return true;
        }
        case kIdVoiceAssistantConfigurationRequest: {
            if (state_.voice_owner_fd != fd_)
                return Send(::VoiceAssistantConfigurationResponse{});
            ::VoiceAssistantConfigurationRequest m;
            if (!m.ParseFromArray(frame.payload.data(),
                                  static_cast<int>(frame.payload.size()))) {
                LVA_LOGE(kTag, "[%s] VoiceAssistantConfigurationRequest parse failed",
                         peer_label_.c_str());
                return false;
            }
            if (state_.handle_voice_message) {
                state_.handle_voice_message(
                    kIdVoiceAssistantConfigurationRequest, m);
            }
            return true;
        }
        case kIdVoiceAssistantSetConfiguration: {
            if (state_.voice_owner_fd != fd_) return true;
            ::VoiceAssistantSetConfiguration m;
            if (!m.ParseFromArray(frame.payload.data(),
                                  static_cast<int>(frame.payload.size()))) {
                LVA_LOGE(kTag, "[%s] VoiceAssistantSetConfiguration parse failed",
                         peer_label_.c_str());
                return false;
            }
            if (state_.handle_voice_message) {
                state_.handle_voice_message(
                    kIdVoiceAssistantSetConfiguration, m);
            }
            return true;
        }
        case kIdVoiceAssistantEventResponse: {
            if (state_.voice_owner_fd != fd_) return true;
            ::VoiceAssistantEventResponse m;
            if (!m.ParseFromArray(frame.payload.data(),
                                  static_cast<int>(frame.payload.size()))) {
                LVA_LOGE(kTag, "[%s] VoiceAssistantEventResponse parse failed",
                         peer_label_.c_str());
                return false;
            }
            if (state_.handle_voice_message) {
                state_.handle_voice_message(
                    kIdVoiceAssistantEventResponse, m);
            }
            return true;
        }
        case kIdVoiceAssistantTimerEventResponse: {
            if (state_.voice_owner_fd != fd_) return true;
            ::VoiceAssistantTimerEventResponse m;
            if (!m.ParseFromArray(frame.payload.data(),
                                  static_cast<int>(frame.payload.size()))) {
                LVA_LOGE(kTag, "[%s] VoiceAssistantTimerEventResponse parse failed",
                         peer_label_.c_str());
                return false;
            }
            if (state_.handle_voice_message) {
                state_.handle_voice_message(
                    kIdVoiceAssistantTimerEventResponse, m);
            }
            return true;
        }
        case kIdHomeassistantActionResponse: {
            if (state_.voice_owner_fd != fd_ || !actions_subscribed_) return true;
            ::HomeassistantActionResponse m;
            if (!m.ParseFromArray(frame.payload.data(),
                                  static_cast<int>(frame.payload.size()))) {
                LVA_LOGE(kTag, "[%s] HomeassistantActionResponse parse failed",
                         peer_label_.c_str());
                return false;
            }
            if (state_.handle_voice_message) {
                state_.handle_voice_message(
                    kIdHomeassistantActionResponse, m);
            }
            return true;
        }
        case kIdVoiceAssistantAnnounceRequest: {
            ::VoiceAssistantAnnounceRequest m;
            if (!m.ParseFromArray(frame.payload.data(),
                                  static_cast<int>(frame.payload.size()))) {
                LVA_LOGE(kTag, "[%s] VoiceAssistantAnnounceRequest parse failed",
                         peer_label_.c_str());
                return false;
            }
            if (state_.voice_owner_fd != fd_) {
                // Core awaits a second result for ask_question. Closing this
                // requester before a receipt fails _do_announce immediately.
                if (m.start_conversation()) return false;
                ::VoiceAssistantAnnounceFinished done;
                done.set_success(false);
                return Send(done);
            }
            if (state_.handle_voice_message) {
                state_.handle_voice_message(
                    kIdVoiceAssistantAnnounceRequest, m);
            }
            return true;
        }

        default:
            LVA_LOGD(kTag, "[%s] ignoring unhandled message type %u",
                     peer_label_.c_str(), frame.msg_type_id);
            return true;
    }
}

bool Connection::OnWritable() {
    if (closed_) return false;
    if (write_buf_.empty()) return true;
    while (!write_buf_.empty()) {
        const ssize_t n = ::send(fd_, write_buf_.data(), write_buf_.size(),
                                 MSG_NOSIGNAL);
        if (n > 0) {
            const std::size_t sent = static_cast<std::size_t>(n);
            if (sent >= write_buf_.size()) {
                write_buf_.clear();
            } else {
                write_buf_.erase(
                    write_buf_.begin(),
                    write_buf_.begin() + static_cast<std::ptrdiff_t>(sent));
            }
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return true;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        LVA_LOGE(kTag, "[%s] send failed: %s", peer_label_.c_str(),
                 std::strerror(errno));
        return FailWrite();
    }
    return SetWriteInterest(false);
}

bool Connection::FailWrite() {
    // Keep ownership of the fd until ApiServer erases this connection. Closing
    // here could let accept() reuse it while it is still a key in connections_.
    closed_ = true;
    ::shutdown(fd_, SHUT_RDWR);
    write_buf_.clear();
    return false;
}

bool Connection::SetWriteInterest(bool enabled) {
    epoll_event ev{};
    ev.events = EPOLLIN | EPOLLRDHUP | (enabled ? EPOLLOUT : 0u);
    ev.data.fd = fd_;
    if (::epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, fd_, &ev) < 0) {
        LVA_LOGE(kTag, "[%s] epoll_ctl(write interest) failed: %s",
                 peer_label_.c_str(), std::strerror(errno));
        return FailWrite();
    }
    return true;
}

bool Connection::QueueWrite(std::span<const std::uint8_t> bytes) {
    if (bytes.size() > kMaxWriteBufferBytes - write_buf_.size()) {
        LVA_LOGE(kTag, "[%s] write buffer overflow (%zu + %zu bytes, limit %zu), closing",
                 peer_label_.c_str(), write_buf_.size(), bytes.size(),
                 kMaxWriteBufferBytes);
        return FailWrite();
    }
    const bool was_empty = write_buf_.empty();
    write_buf_.insert(write_buf_.end(), bytes.begin(), bytes.end());
    return !was_empty || write_buf_.empty() || SetWriteInterest(true);
}

bool Connection::SendRaw(std::span<const std::uint8_t> bytes) {
    if (closed_) return false;

    if (!write_buf_.empty()) {
        return QueueWrite(bytes);
    }

    std::size_t sent_total = 0;
    while (sent_total < bytes.size()) {
        const ssize_t n = ::send(fd_, bytes.data() + sent_total,
                                 bytes.size() - sent_total, MSG_NOSIGNAL);
        if (n > 0) {
            sent_total += static_cast<std::size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return QueueWrite(bytes.subspan(sent_total));
        }
        LVA_LOGE(kTag, "[%s] send failed: %s", peer_label_.c_str(),
                 std::strerror(errno));
        return FailWrite();
    }
    return true;
}

bool Connection::SendSerializedMessage(std::uint32_t msg_type_id,
                                       const ::google::protobuf::MessageLite& msg) {
    std::string payload;
    if (!msg.SerializeToString(&payload)) {
        LVA_LOGE(kTag, "[%s] failed to serialize msg type %u",
                 peer_label_.c_str(), msg_type_id);
        return false;
    }
    LVA_LOGD(kTag, "[%s] -> type=%u (%.*s) len=%zu",
             peer_label_.c_str(), msg_type_id,
             static_cast<int>(MessageName(msg_type_id).size()),
             MessageName(msg_type_id).data(),
             payload.size());
    auto frame = EncodeFrame(msg_type_id, payload);
    return SendRaw(std::span<const std::uint8_t>(frame.data(), frame.size()));
}

std::function<void(std::uint32_t,
                   const ::google::protobuf::MessageLite&)>
Connection::MakeSink() {
    return [this](std::uint32_t msg_type_id,
                  const ::google::protobuf::MessageLite& msg) {
        SendSerializedMessage(msg_type_id, msg);
    };
}

}  // namespace lva::proto
