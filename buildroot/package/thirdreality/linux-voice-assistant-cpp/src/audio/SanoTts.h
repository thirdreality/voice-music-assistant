#pragma once

#include <functional>
#include <memory>
#include <atomic>
#include <string>

#include "audio/ITextToSpeech.h"

namespace lva::audio {

// Neural TTS: eSpeak-NG text -> Piper phoneme ids, then the sanoTTS
// piperlite "amy" voice (duration + acoustic + decoder, third_party/sanotts)
// -> 22.05 kHz PCM. The voice files (fp32 front, int8 decoder) are mmapped
// and used in place. The decoder runs in fixed-size chunks so peak memory
// does not grow with the reply length.
//
// eSpeak-NG has process-global state: one instance only, all calls from the
// same thread.
class SanoTts final : public ITextToSpeech {
   public:
    struct Config {
        std::string espeak_data_dir;  // espeak-ng-data (G2P only)
        std::string voice_dir;        // front_f32.bin, dec_q8.bin
        float       speed   = 1.0f;   // >1 faster
        int         threads = 2;      // decoder threads, 1-4
    };

    explicit SanoTts(Config config);
    ~SanoTts() override;

    bool Start() override;
    void Stop() override;
    bool Synthesize(const std::string& text,
                    std::vector<std::int16_t>& out_pcm) override;
    // Cooperative cancellation between model stages and decoder chunks.
    // Progress runs on the synthesis thread after completed stages/chunks.
    bool Synthesize(const std::string& text,
                    std::vector<std::int16_t>& out_pcm,
                    const std::atomic<bool>& cancelled);
    bool Synthesize(const std::string& text,
                    std::vector<std::int16_t>& out_pcm,
                    const std::atomic<bool>& cancelled,
                    const std::function<void()>& progress);
    // Deliver decoder cores without overlap or a whole-utterance PCM allocation.
    // The sink runs on the engine thread and must not wait for a consumer.
    using PcmSink = std::function<void(const std::int16_t*, std::size_t)>;
    bool SynthesizeStream(const std::string& text, const std::atomic<bool>& cancelled,
                          const PcmSink& sink);
    int SampleRate() const override;

    // Takes effect from the next Synthesize(). Same thread as Synthesize().
    void SetSpeed(float speed);
    void SetLowPower(bool enabled);

   private:
    bool SynthesizeImpl(const std::string& text,
                        std::vector<std::int16_t>& out_pcm,
                        const std::atomic<bool>* cancelled,
                        const std::function<void()>& progress,
                        const PcmSink& sink = {});
    struct Impl;
    Config                config_;
    std::unique_ptr<Impl> impl_;
};

}  // namespace lva::audio
