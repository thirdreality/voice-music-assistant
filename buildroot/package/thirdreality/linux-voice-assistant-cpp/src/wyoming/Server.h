#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

namespace lva::audio { class SpeechEngineManager; }

namespace lva::wyoming {
struct Options {
    bool stt = false;
    bool tts = false;
    std::uint16_t stt_port = 10301;
    std::uint16_t tts_port = 10201;
    std::string bind = "0.0.0.0";
    std::string allow_host;
    int idle_seconds = 120;
};

class Server {
   public:
    Server(Options options, std::string name, audio::SpeechEngineManager& engines);
    ~Server();
    void Update(bool stt, bool tts, float speed, int voice_fd);

   private:
    void Loop();
    struct State {
        bool stt = false, tts = false;
        float speed = 1.f;
        std::string peer;
    };
    Options options_;
    std::string name_;
    audio::SpeechEngineManager& engines_;
    std::mutex mutex_;
    std::condition_variable changed_;
    State state_;
    std::atomic<bool> stopping_{false};
    std::thread worker_;
};
}  // namespace lva::wyoming
