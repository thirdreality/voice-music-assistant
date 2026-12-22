#include "wyoming/Protocol.h"

#include <sys/socket.h>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <stdexcept>

namespace lva::wyoming {
namespace {
using Json = nlohmann::json;
constexpr std::size_t kMaxJson = 16384;
constexpr std::size_t kMaxChunk = 65536;

Json Object(const std::string& bytes) {
    auto value = Json::parse(bytes, [](int depth, auto, auto&) {
        if (depth > 12) throw std::invalid_argument("nested data");
        return true;
    });
    if (!value.is_object()) throw std::invalid_argument("object required");
    return value;
}

std::size_t Length(const Json& header, const char* name, std::size_t limit) {
    auto it = header.find(name);
    if (it == header.end()) return 0;
    if (!it->is_number_unsigned() || it->get<std::uint64_t>() > limit)
        throw std::invalid_argument("invalid length");
    return it->get<std::size_t>();
}
}  // namespace

void Protocol::Fill() {
    if (pos_ < end_) return;
    ssize_t n;
    do {
        n = recv(fd_, buffer_.data(), buffer_.size(), 0);
    } while (n < 0 && errno == EINTR);
    if (n <= 0) throw std::runtime_error("read failed");
    pos_ = 0;
    end_ = n;
}

void Protocol::ReadBytes(void* dest, std::size_t size) {
    auto* p = static_cast<char*>(dest);
    while (size) {
        Fill();
        const auto n = std::min(end_ - pos_, size);
        std::memcpy(p, buffer_.data() + pos_, n);
        p += n;
        pos_ += n;
        size -= n;
    }
}

Event Protocol::Read() {
    std::string line;
    for (;;) {
        Fill();
        char ch = buffer_[pos_++];
        if (ch == '\n') break;
        if (line.size() >= kMaxJson) throw std::invalid_argument("header too long");
        line += ch;
    }
    auto header = Object(line);
    Event event;
    event.type = header.at("type").get<std::string>();
    event.data = header.value("data", Json::object());
    if (!event.data.is_object()) throw std::invalid_argument("data object required");
    if (auto size = Length(header, "data_length", kMaxJson)) {
        std::string data(size, '\0');
        ReadBytes(data.data(), size);
        event.data.update(Object(data));
    }
    const auto length = Length(header, "payload_length", kMaxChunk);
    if (length && event.type != "audio-chunk") throw std::invalid_argument("unexpected payload");
    event.payload.resize(length);
    ReadBytes(event.payload.data(), length);
    return event;
}

void Protocol::Send(const void* bytes, std::size_t size) {
    auto* p = static_cast<const char*>(bytes);
    while (size) {
        // Rely on the socket's SO_SNDTIMEO instead of MSG_DONTWAIT so a
        // transiently full Wi-Fi TX buffer does not abort streaming TTS/STT.
        auto n = send(fd_, p, size, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) throw std::runtime_error("write failed");
        p += n;
        size -= n;
    }
}

void Protocol::Write(const std::string& type, const Json& data, const void* bytes, std::size_t size) {
    Json header{{"type", type}};
    if (!data.is_null()) header["data"] = data;
    if (size) header["payload_length"] = size;
    const auto line = header.dump() + "\n";
    Send(line.data(), line.size());
    if (size) Send(bytes, size);
}

void Protocol::Error(const char* code, const char* message) noexcept {
    try {
        Write("error", {{"code", code}, {"text", message}});
    } catch (...) {
        // A disconnected peer cannot receive an error.
    }
}
}  // namespace lva::wyoming
