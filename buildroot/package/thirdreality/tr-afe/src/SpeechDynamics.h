#pragma once

#include "tr_afe/Frontend.h"

#include <algorithm>
#include <cmath>

namespace tr_afe {

// Final speech-only level control. Both inputs have already passed spatial
// processing and echo cancellation. The two wake streams stay independent.
// All thresholds are RMS in S16 units. Each frame spans 10 ms.
class SpeechDynamics {
public:
    using Frame = std::array<float, kFrameSamples>;

    void Process(Output& out, const Frame& before_ns, bool cue, bool render) {
        const auto& state = out.diagnostics;
        if (!state.primary_ok || !state.secondary_ok || state.render_active ||
            (out.playback_active && !cue)) {
            *this = {};
            if (cue) phase_ = Phase::Bypass;
            in_cue_ = cue;
            return;
        }

        const float rms = Rms(out.speech);
        if (cue && !in_cue_) {
            *this = {};
            // The first frame still reflects the near-end level before the
            // DAC starts. Expand only when the onset is in the soft knee.
            if (rms < 80.f) phase_ = Phase::Waiting;
            else if (rms < 160.f) phase_ = Phase::Overlap;
            else phase_ = Phase::Bypass;
        }
        in_cue_ = cue;
        // Bound all post-cue adjustments, including a missing render.
        if (phase_ != Phase::Idle && age_ < 400) ++age_;
        if (!cue && age_ == 400) *this = {};

        switch (phase_) {
        case Phase::Waiting:
            // Require a quiet lead-in and an actual cue on the loopback.
            if (!cue || rms > 160.f) phase_ = Phase::Bypass;
            else if (render) phase_ = age_ > 10 ? Phase::Delayed : Phase::Bypass;
            break;
        case Phase::Delayed:
            if (render) {
                since_render_ = hold_ = 0;
                mix_ = 0.f;
            } else {
                ProtectDelayed(out, before_ns);
            }
            break;
        case Phase::Overlap: {
            // With gain held through the cue, residual sound in the gaps
            // can resemble another syllable. Open within one frame, close
            // gradually and never remove samples from the command.
            if (age_ > 180) {
                Ramp(out, 1.f);
                phase_ = Phase::Bypass;
                break;
            }
            const float target = 0.45f + 0.55f * std::clamp(rms / 80.f - 1.f, 0.f, 1.f);
            Ramp(out, std::max(target, gain_ + 0.5f * (target - gain_)));
            break;
        }
        case Phase::Idle:
            QuietTail(out, rms);
            break;
        case Phase::Bypass:
            break;
        }
    }

private:
    enum class Phase { Idle, Waiting, Delayed, Overlap, Bypass };

    template <class Samples>
    static float Rms(const Samples& frame) {
        float sum = 0.f;
        for (float x : frame) sum += x * x;
        return std::sqrt(sum / kFrameSamples);
    }

    void Ramp(Output& out, float next) {
        if (gain_ == 1.f && next == 1.f) return;
        // Keep the boundary sample continuous for a joined syllable.
        // The idle ramp reaches unity on the last sample of an onset.
        const std::size_t start = phase_ == Phase::Overlap ? 0 : 1;
        for (std::size_t i = 0; i < kFrameSamples; ++i) {
            const float gain = gain_ + (next - gain_) * (i + start) / kFrameSamples;
            out.speech[i] = static_cast<std::int16_t>(std::lround(gain * out.speech[i]));
        }
        gain_ = next;
        out.speech_gain *= next;
    }

    void QuietTail(Output& out, float rms) {
        // Without playback, lower only the noise floor after 300 ms of
        // sustained quiet following speech. Restore on the next onset.
        if (rms > 320.f) recent_ = 180;
        quiet_ = recent_ && rms < 40.f ? std::min(30u, quiet_ + 1) : 0;
        if (recent_ && quiet_ < 30) --recent_;
        Ramp(out, quiet_ >= 30 ? gain_ + 0.25f * (0.5f - gain_) : 1.f);
    }

    void ProtectDelayed(Output& out, const Frame& before_ns) {
        // Flush the cue and the filter overlap before inspecting new
        // speech. The existing playback gain cap prevents double boost.
        constexpr float pcm = 32768.f;
        constexpr float limit = 48.f;  // speech AGC starting gain
        if (++since_render_ <= 6) return;
        const float rms = Rms(before_ns) * pcm;
        if (rms > 48.f || since_render_ > 300 || out.speech_gain <= 0.f) {
            phase_ = Phase::Bypass;
            return;
        }
        // When boost returns mid-phrase, keep some consonant detail
        // without amplifying the NS output. Hold across short pauses.
        if (rms >= 7.f && out.speech_gain > limit && since_render_ < 260) hold_ = 20;
        if (!hold_ && mix_ < 0.001f) return;
        const float next = hold_ ? 1.f : mix_ * 0.8f;
        if (hold_) --hold_;
        const float gain = std::min(limit, out.speech_gain);
        for (std::size_t i = 0; i < kFrameSamples; ++i) {
            const float mix = mix_ + (next - mix_) * (i + 1) / kFrameSamples;
            const float input = out.speech[i] / pcm;
            const float voice = gain * (0.5f * before_ns[i] + 0.5f * input / out.speech_gain);
            const float sample = (input + mix * (voice - input)) * pcm;
            out.speech[i] = static_cast<std::int16_t>(std::lround(std::clamp(sample, -31130.f, 31130.f)));
        }
        mix_ = next;
        out.speech_gain += mix_ * (gain - out.speech_gain);
    }

    Phase phase_ = Phase::Idle;
    bool in_cue_ = false;
    unsigned age_ = 0, since_render_ = 0, hold_ = 0;
    unsigned recent_ = 0, quiet_ = 0;
    float gain_ = 1.f, mix_ = 0.f;
};

}  // namespace tr_afe
