#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "audio/ISpeechToText.h"

struct whisper_context;
struct whisper_state;

namespace lva::audio {

// whisper.cpp STT. Not streaming: audio is buffered behind an energy VAD and
// the utterance is decoded in one pass once speech is followed by silence.
// The decoder state is allocated only for the duration of each decode.
class WhisperStt final : public ISpeechToText {
   public:
    struct Config {
        std::string model_path;
        int         num_threads = 4;

        // Energy VAD on 10 ms frames.
        float speech_dbfs          = -55.0f;
        int   min_speech_ms        = 150;
        int   trailing_silence_ms  = 800;
        int   no_speech_timeout_ms = 5000;
        // Keep audio from soft consonants before VAD confirmation without
        // pulling the preceding wake word into the decoder window.
        int   pre_roll_ms          = 300;
        // The wake chime tail must not start speech detection.
        int   ignore_head_ms       = 600;
    };

    explicit WhisperStt(Config config);
    ~WhisperStt() override;

    bool Start() override;
    void Stop() override;
    void AcceptWaveform(const std::int16_t* pcm, std::size_t n) override;
    void InputFinished() override;
    // Already segmented by Assist. Never apply local cue or endpoint detection.
    // Cover Home Assistant's 25 s VAD window plus pre-roll; Transcribe() still
    // bounds the encoder window to kMaxClip (~13.7 s) after trimming silence.
    static constexpr std::size_t kMaxExternalSamples = 30 * 16000;
    bool DecodeExternal(const std::vector<std::int16_t>& pcm, std::atomic<bool>& cancelled,
                        bool playing, std::string& result,
                        std::span<const std::int16_t> raw = {});
    std::string Result() const override { return text_; }
    bool IsFinal() const override { return final_; }
    void Reset() override;
    void BeginUtterance(bool guard_wake_chime) override;

   private:
    enum class Background { kNormal, kQuiet, kSteadyNoise };

    struct VoiceActivity {
        void Update(float level, float threshold, std::size_t frame_end, int onset_ms);

        std::size_t start = 0;
        std::size_t end = 0;
        int onset_duration_ms = 0;
        float peak = 0.0f;
        bool confirmed = false;
    };

    void ProfileBackground(float rms);
    const VoiceActivity& SelectActivity() const;
    bool DecodeClip(std::span<const std::int16_t> pcm, std::span<const float> rms,
                    std::atomic<bool>& cancelled, bool playing, std::string& result,
                    bool allow_retry = false, std::span<const std::int16_t> raw = {});
    bool Transcribe(const VoiceActivity* external = nullptr,
                    std::atomic<bool>* cancelled = nullptr, bool playing = false,
                    bool allow_retry = false, std::span<const std::int16_t> raw = {},
                    std::span<const std::int16_t> pcm = {});

    Config           config_;
    const float      speech_rms_;
    whisper_context* ctx_   = nullptr;
    whisper_state*   state_ = nullptr;

    std::vector<float> audio_;
    float frame_energy_ = 0.f;
    int frame_samples_ = 0;
    std::array<float, 60> background_frames_{};  // One RMS value per 10 ms.
    std::size_t background_count_ = 0;
    float background_rms_ = 0.0f;
    Background background_ = Background::kNormal;
    VoiceActivity normal_;
    VoiceActivity quiet_;
    bool guard_wake_chime_ = true;
    int elapsed_ms_ = 0;
    bool final_ = false;
    std::string text_;
};

}  // namespace lva::audio
