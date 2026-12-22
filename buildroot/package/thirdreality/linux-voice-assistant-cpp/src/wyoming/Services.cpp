#include "wyoming/Services.h"

#include <algorithm>
#include <cstring>
#include <stdexcept>

#include "audio/ExternalSpeech.h"
#include "audio/SpeechEngineManager.h"
#include "wyoming/Protocol.h"

namespace lva::wyoming {
namespace {
using Json = nlohmann::json;
using Engines = audio::SpeechEngineManager;

Json Info(Service service, const std::string& name) {
    Json program{{"name", name}, {"installed", true}, {"version", "1"},
                 {"description", name}, {"attribution", {{"name", "Third Reality"},
                    {"url", "https://github.com/thirdreality/voice-music-assistant"}}}};
    auto model = program;
    if (service == Service::Stt) {
        model["name"] = "tiny.en";
        model["languages"] = {"en", "en-US"};
        program["models"] = Json::array({model});
        program["requires_external_vad"] = true;
        return {{"asr", Json::array({program})}};
    }
    model["name"] = "amy";
    model["description"] = "Amy";
    model["languages"] = {"en-US", "en"};
    program["voices"] = Json::array({model});
    program["supports_synthesize_streaming"] = true;
    return {{"tts", Json::array({program})}};
}

void CheckFormat(const Json& data) {
    if (data.at("rate") != 16000 || data.at("channels") != 1 || data.at("width") != 2)
        throw std::invalid_argument("expected mono 16 kHz S16LE");
}

void Recognize(Protocol& wire, const Event& request, Engines& engines, std::atomic<bool>& cancel) {
    auto language = request.data.value("language", "en");
    if (language != "en" && !language.starts_with("en-") && !language.starts_with("en_"))
        throw std::invalid_argument("unsupported language");
    auto start = wire.Read();
    if (start.type != "audio-start") throw std::invalid_argument("expected audio-start");
    CheckFormat(start.data);
    std::vector<std::int16_t> pcm;
    for (int count = 0; !cancel; ++count) {
        if (count >= 4096) throw std::invalid_argument("too many chunks");
        auto chunk = wire.Read();
        if (chunk.type == "audio-stop") break;
        if (chunk.type != "audio-chunk" || chunk.payload.size() % 2)
            throw std::invalid_argument("invalid audio chunk");
        CheckFormat(chunk.data);
        if (chunk.payload.empty()) continue;
        const auto offset = pcm.size();
        const auto size = offset + chunk.payload.size() / 2;
        if (size > audio::WhisperStt::kMaxExternalSamples)
            throw std::invalid_argument("utterance exceeds 30 seconds");
        pcm.resize(size);
        std::memcpy(pcm.data() + offset, chunk.payload.data(), chunk.payload.size());
    }
    std::string text;
    if (!engines.Run(Engines::Priority::Stt, &cancel, [&] {
            std::vector<std::int16_t> raw;
            bool matched = false;
            const auto marker = engines.wake_prefix.Take(pcm, &raw, &matched);
            const auto skip = audio::external_speech::AfterWake(pcm, marker);
            if (skip) {
                pcm.erase(pcm.begin(), pcm.begin() + skip);
                raw.clear();
            } else if (matched && audio::external_speech::SoftenJoinedWake(pcm, marker)) {
                // No second wake taper or raw-channel retry on a softened clip.
                raw.clear();
            }
            return engines.stt.DecodeExternal(pcm, cancel, engines.Playing(), text, raw);
        })) {
        wire.Error("unavailable", "Speech recognition busy or interrupted");
        return;
    }
    wire.Write("transcript", {{"text", text}, {"language", language}});
}

void Synthesize(Protocol& wire, const Event& request, Engines& engines,
                std::atomic<bool>& cancel, float speed) {
    if (auto voice = request.data.find("voice"); voice != request.data.end() &&
        !voice->is_null() && voice->value("name", "amy") != "amy")
        throw std::invalid_argument("unsupported voice");
    const bool streaming = request.type == "synthesize-start";
    constexpr std::size_t kMaxText = 4096;
    constexpr std::size_t kPhrase = 160;
    std::string pending;
    std::size_t received = 0;
    bool started = false;
    auto speak = [&](bool flush) {
        while (!pending.empty()) {
            auto end = pending.find_first_of(".!?\n");
            if (end >= kPhrase && pending.size() > kPhrase) {
                end = pending.rfind(' ', kPhrase - 1);
                if (end == std::string::npos) throw std::invalid_argument("word too long");
            } else if (end == std::string::npos) {
                if (!flush) return true;
                end = pending.size() - 1;
            }
            auto phrase = pending.substr(0, end + 1);
            pending.erase(0, end + 1);
            if (phrase.find_first_not_of(" \t\r\n.,!?;:") == std::string::npos) continue;
            if (!engines.Run(Engines::Priority::Tts, &cancel, [&] {
                    auto& tts = engines.tts;
                    if (!tts.Start()) return false;
                    tts.SetSpeed(speed);
                    tts.SetLowPower(engines.Playing());
                    const Json format{{"rate", tts.SampleRate()}, {"width", 2}, {"channels", 1}};
                    return tts.SynthesizeStream(phrase, cancel, [&](const auto* pcm, std::size_t n) {
                        if (!started) wire.Write("audio-start", format);
                        started = true;
                        wire.Write("audio-chunk", format, pcm, n * sizeof(*pcm));
                        engines.YieldToStt();
                    });
                })) {
                wire.Error("unavailable", "Speech synthesis busy or interrupted");
                return false;
            }
        }
        return true;
    };
    auto append = [&](const Event& event) {
        const auto& text = event.data.at("text").get_ref<const std::string&>();
        received += text.size();
        if (received > kMaxText || text.find('\0') != std::string::npos)
            throw std::invalid_argument("invalid text length");
        pending += text;
    };
    if (!streaming) {
        append(request);
    } else {
        // HA also sends the full text before synthesize-stop for non-streaming
        // engines. Never synthesize that copy after receiving chunks.
        for (int count = 0; !cancel; ++count) {
            if (count >= 4096) throw std::invalid_argument("too many text events");
            auto event = wire.Read();
            if (event.type == "synthesize-stop") break;
            if (event.type == "synthesize" && received) continue;
            if (event.type != "synthesize-chunk" && event.type != "synthesize")
                throw std::invalid_argument("unexpected text event");
            append(event);
            if (!speak(false)) return;
        }
    }
    if (!speak(true)) return;
    if (!started) throw std::invalid_argument("no text");
    wire.Write("audio-stop");
    if (streaming) wire.Write("synthesize-stopped");
}
}  // namespace

void Serve(int fd, Service service, const std::string& name, Engines& engines,
           std::atomic<bool>& cancelled, float speed) {
    Protocol wire(fd);
    try {
        const auto request = wire.Read();
        if (request.type == "describe") {
            wire.Write("info", Info(service, name));
        } else if (service == Service::Stt && request.type == "transcribe") {
            Recognize(wire, request, engines, cancelled);
        } else if (service == Service::Tts &&
                   (request.type == "synthesize" || request.type == "synthesize-start")) {
            Synthesize(wire, request, engines, cancelled, speed);
        } else {
            wire.Error("unsupported", "Unsupported Wyoming request");
        }
    } catch (const std::invalid_argument& e) {
        wire.Error("invalid-input", e.what());
    } catch (...) {
        wire.Error("invalid-request", "Incomplete or invalid Wyoming request");
    }
}
}  // namespace lva::wyoming
