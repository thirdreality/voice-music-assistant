#pragma once

#include <atomic>
#include <string>

namespace lva::audio { class SpeechEngineManager; }

namespace lva::wyoming {

enum class Service { Stt, Tts };

void Serve(int fd, Service service, const std::string& name,
           audio::SpeechEngineManager& engines, std::atomic<bool>& cancelled, float speed);

}  // namespace lva::wyoming
