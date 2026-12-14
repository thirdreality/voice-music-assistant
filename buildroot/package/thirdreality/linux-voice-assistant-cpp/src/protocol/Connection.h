
#pragma once

#include <cstddef>
#include <cstdint>
#include <chrono>
#include <functional>
#include <memory>
#include <google/protobuf/message_lite.h>
#include <span>
#include <optional>
#include <string>
#include <vector>

#include "protocol/Frame.h"
#include "protocol/MessageRegistry.h"

namespace lva::state {
class ServerState;
}  // namespace lva::state

namespace lva::proto {

class Connection : public std::enable_shared_from_this<Connection> {
   public:
    Connection(int fd, int epoll_fd,
               lva::state::ServerState& state,
               std::string peer_label);
    ~Connection();

    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;
    Connection(Connection&&) = delete;
    Connection& operator=(Connection&&) = delete;

    int fd() const noexcept { return fd_; }

    bool closed() const noexcept { return closed_; }

    bool authenticated() const noexcept { return authenticated_; }

    // Set by SubscribeVoiceAssistantRequest; voice traffic goes only here.
    bool voice_subscribed() const noexcept { return voice_subscribed_; }
    bool actions_subscribed() const noexcept { return actions_subscribed_; }
    bool wants_wake_word_audio() const noexcept { return wake_word_audio_requested_; }

    bool OnReadable();

    bool OnWritable();

    void PollTimeSync(std::chrono::steady_clock::time_point now =
                          std::chrono::steady_clock::now());

    template <typename T>
    bool Send(const T& message);

    std::function<void(std::uint32_t,
                       const ::google::protobuf::MessageLite&)>
        MakeSink();

    void Close();
    void OnVoiceOwnerLost();

    bool SendSerializedMessage(std::uint32_t msg_type_id,
                               const ::google::protobuf::MessageLite& msg);

   private:
    bool ProcessBuffer();
    bool DispatchFrame(const InboundFrame& frame);
    bool SendRaw(std::span<const std::uint8_t> bytes);
    bool QueueWrite(std::span<const std::uint8_t> bytes);
    bool SetWriteInterest(bool enabled);
    bool FailWrite();

    int fd_;
    int epoll_fd_;  // Borrowed from ApiServer; all sends run on its loop thread.
    bool closed_ = false;
    bool authenticated_ = false;
    bool voice_subscribed_ = false;
    bool voice_subscription_blocked_ = false;
    bool actions_subscribed_ = false;
    bool wake_word_audio_requested_ = false;
    std::chrono::steady_clock::time_point next_time_request_{};
    std::size_t time_retry_step_ = 0;
    std::optional<std::chrono::steady_clock::time_point> time_request_started_;
    lva::state::ServerState& state_;
    std::string peer_label_;

    std::vector<std::uint8_t> read_buf_;

    std::vector<std::uint8_t> write_buf_;
};

template <typename T>
bool Connection::Send(const T& message) {
    return SendSerializedMessage(MessageId<T>(), message);
}

}  // namespace lva::proto
