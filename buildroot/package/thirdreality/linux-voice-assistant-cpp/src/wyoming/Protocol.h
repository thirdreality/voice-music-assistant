#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>

namespace lva::wyoming {

struct Event {
    std::string type;
    nlohmann::json data;
    std::vector<std::uint8_t> payload;
};

// One buffered reader per connection. Wyoming headers may be followed by a
// separate JSON data block, then raw binary, with no extra line terminator.
class Protocol {
   public:
    explicit Protocol(int fd) : fd_(fd) {}
    Event Read();
    void Write(const std::string& type, const nlohmann::json& data = nullptr,
               const void* bytes = nullptr, std::size_t size = 0);
    void Error(const char* code, const char* message) noexcept;
   private:
    void Fill();
    void ReadBytes(void* dest, std::size_t size);
    void Send(const void* bytes, std::size_t size);
    int fd_;
    std::array<char, 4096> buffer_;
    std::size_t pos_ = 0, end_ = 0;
};

}  // namespace lva::wyoming
