#include "tr_afe/GainControl.h"

#include <algorithm>
#include <cmath>

namespace tr_afe {
namespace {

constexpr float kPcmScale = 32768.f;
constexpr float kPeak = 0.95f;
constexpr float kInitialNoiseRms = 2.f / kPcmScale;
constexpr float kMinVoiceRms = 3.f / kPcmScale;
constexpr unsigned kNoiseBlockFrames = 10;
constexpr unsigned kVoiceOnsetFrames = 3;
constexpr unsigned kVoiceHoldFrames = 20;

float RmsFromDbfs(float dbfs) {
    return std::pow(10.f, dbfs / 20.f);
}

}  // namespace

GainControl::GainControl(Target target) noexcept
    : profile_(target == Target::kWake || target == Target::kAutoWake
                   ? Profile{2.6f, 4.f, RmsFromDbfs(-50), RmsFromDbfs(-72), RmsFromDbfs(-66), 0.5f}
                   : Profile{48.f, 64.f, RmsFromDbfs(-32), RmsFromDbfs(-60), RmsFromDbfs(-52), 0.f}),
      target_(target) {
    Reset();
}

void GainControl::SetSpeechBoostDb(int db) noexcept {
    db = std::clamp(db, 0, 12);
    if (db == boost_db_) return;
    boost_db_ = db;
    speech_boost_ = RmsFromDbfs(static_cast<float>(db));
}

bool GainControl::NeedsCueProtection(const std::array<float, kFrameSamples>& speech) const noexcept {
    // A consonant can begin before the three-frame onset confirmation.
    // Keep normal suppression for strong vowels, allowing 6 dB over
    // the speech target for variation across individual 10 ms frames.
    if (!hold_frames_ && !onset_frames_) return false;
    float power = 0.f;
    for (const float x : speech) power += x * x;
    return std::sqrt(power / kFrameSamples) * applied_gain_ < 2.f * profile_.speech_rms;
}

void GainControl::Reset() noexcept {
    in_chime_ = false;
    pending_gain_ = 0.f;
    resume_frames_ = 0;
    cue_quiet_frames_ = late_voice_frames_ = 0;
    late_voice_limit_ = 0.f;
    chime_floor_ = 0.f;
    noise_blocks_.fill(kInitialNoiseRms);
    noise_index_ = 0;
    // A fresh noise window can misclassify steady background as speech.
    boost_warmup_ = noise_blocks_.size() * kNoiseBlockFrames + kVoiceHoldFrames;
    noise_frames_ = onset_frames_ = hold_frames_ = 0;
    block_min_ = 1.f;
    noise_rms_ = kInitialNoiseRms;
    speech_rms_ = 0.f;
    gain_ = profile_.starting_gain;
    unboosted_gain_ = applied_gain_ = gain_;
}

float GainControl::SpeechBoost(bool speech, bool playback_active) const noexcept {
    // Always use the unboosted ramp on playback, even on the first frame.
    if (boost_warmup_ || playback_active || !speech) return 1.f;
    if (target_ != Target::kFarFieldSpeech || boost_db_ != 0) return speech_boost_;

    // Automatic far-field compensation must not stack with manual boost.
    const float predicted = std::max(speech_rms_, kMinVoiceRms) * gain_;
    const float room = RmsFromDbfs(-28.f) / predicted;
    const float noise_limit = RmsFromDbfs(-44.f) / (noise_rms_ * gain_);
    return std::clamp(std::min(room, noise_limit), 1.f, 4.f);
}

float GainControl::Update(float rms, float peak, bool playback_active) noexcept {
    block_min_ = std::min(block_min_, rms);
    if (++noise_frames_ == kNoiseBlockFrames) {
        noise_blocks_[noise_index_] = block_min_;
        noise_index_ = (noise_index_ + 1) % noise_blocks_.size();
        noise_frames_ = 0;
        block_min_ = 1.f;
        // A window of short minima lets sustained noise become the floor
        // while syllables and short transients can still exceed it.
        auto levels = noise_blocks_;
        std::nth_element(levels.begin(), levels.begin() + 1, levels.end());
        noise_rms_ = std::max(1.f / kPcmScale, levels[1]);
    }

    if (!playback_active && rms >= std::max(kMinVoiceRms, noise_rms_ * 2.2f)) {
        onset_frames_ = std::min(onset_frames_ + 1, kVoiceOnsetFrames);
    } else {
        onset_frames_ = 0;
    }
    if (onset_frames_ == kVoiceOnsetFrames) {
        if (hold_frames_ == 0) speech_rms_ = rms;
        const float speed = rms > speech_rms_ ? 0.30f : 0.05f;
        speech_rms_ += speed * (rms - speech_rms_);
        hold_frames_ = kVoiceHoldFrames;
    } else if (hold_frames_ > 0) {
        --hold_frames_;
    }

    const bool speech = hold_frames_ > 0;
    const float noise_ceiling = speech ? profile_.active_noise_rms : profile_.idle_noise_rms;
    // Limit attenuation to 6 dB when the command follows the wake word. The noise
    // ceiling and peak limiter still take precedence, even during speech.
    const float floor = speech && !playback_active ? profile_.voice_gain_floor : 0.f;
    float desired = profile_.starting_gain;
    if (speech) {
        // microWakeWord normalizes its features. Allow 6 dB more room before
        // compressing syllables on the idle Auto beam. Keep the same gain
        // cap for very weak speech and the original noise and peak limits.
        const float level = target_ == Target::kAutoWake && !playback_active
            ? 2.f * profile_.speech_rms : profile_.speech_rms;
        desired = std::max(floor, level / std::max(speech_rms_, kMinVoiceRms));
    }
    float target = std::clamp(std::min(desired, noise_ceiling / noise_rms_),
                              0.25f, profile_.max_gain);
    // During playback, allow recovery to the idle limit without speech boost.
    if (playback_active) target = std::min(target, profile_.starting_gain);
    const float speed = target < gain_ ? (speech ? 0.42f : 0.06f) : 0.12f;
    gain_ += speed * (target - gain_);

    // Bound peaks and abrupt level jumps while the speech estimate catches up.
    // Allow 18 dB of RMS headroom above the speech target.
    const float rms_limit = 8.f * profile_.speech_rms / std::max(rms, kMinVoiceRms);
    const float limit = std::min(kPeak / std::max(peak, kMinVoiceRms), std::max(floor, rms_limit));
    // Keep the trim out of the noise estimator and AGC history. The same
    // peak and RMS limits apply to the final speech level.
    if (boost_warmup_) --boost_warmup_;
    const float base_start = std::min(unboosted_gain_, limit);
    unboosted_gain_ = std::min({gain_, limit, base_start + 0.1f * gain_});
    // A command may already be in progress when the wake cue starts.
    // Hold the previous gain without reapplying manual boost. Never learn a
    // boost from the cue itself, and keep the noise and peak limits.
    if (playback_active && chime_floor_ > 0.f) {
        const float floor_limit = RmsFromDbfs(-44.f) / noise_rms_;
        const float desired_gain = std::max(unboosted_gain_, std::min(chime_floor_, floor_limit));
        const float start = std::min(applied_gain_, limit);
        applied_gain_ = std::min({desired_gain, limit, start + 0.1f * desired_gain});
        return start;
    }
    const float boost = SpeechBoost(speech, playback_active);
    if (boost == 1.f) {
        applied_gain_ = unboosted_gain_;
        return base_start;
    }
    const float output_gain = gain_ * boost;
    const float start = std::min(applied_gain_, limit);
    applied_gain_ = std::min({output_gain, limit, start + 0.1f * output_gain});
    return start;
}

template <typename Sample>
void GainControl::ProcessBlock(const Sample* input, std::size_t length, float input_scale,
                               bool playback_active, std::int16_t* output, bool cleaned_chime,
                               bool cue_render) noexcept {
    float power = 0.f, peak = 0.f;
    for (std::size_t i = 0; i < length; ++i) {
        const float sample = input[i] * input_scale;
        power += sample * sample;
        peak = std::max(peak, std::abs(sample));
    }
    // Keep the same 10 ms normalization and gain ramp for a short final block.
    const float rms = std::sqrt(power / kFrameSamples);
    const bool cue = playback_active && cleaned_chime && target_ == Target::kFarFieldSpeech;
    constexpr unsigned pause = 30;  // 300 ms
    constexpr unsigned short_gap = 15;  // 150 ms
    const float resume_threshold = std::max(2.f * kMinVoiceRms, 2.2f * noise_rms_);
    if (!cue) {
        chime_floor_ = 0.f;
        resume_frames_ = 0;
    } else if (!in_chime_) {
        // The wake word alone can leave the speech detector in its hold
        // interval. Require fresh near-end energy at the cue boundary.
        const bool overlap = hold_frames_ && rms >= resume_threshold;
        chime_floor_ = overlap ? applied_gain_ : 0.f;
        // A stop consonant can straddle the boundary. Remember the
        // pre-cue gain briefly, but never apply it based on history alone.
        pending_gain_ = applied_gain_;
        resume_frames_ = !overlap && !cue_render && hold_frames_ >= kVoiceHoldFrames - 4 ? pause : 0;
    } else if (cue_render) {
        // Never reopen on an echo or a dip in the middle of the cue.
        resume_frames_ = 0;
    } else if (resume_frames_) {
        --resume_frames_;
        if (rms >= resume_threshold) {
            // Preserve the original gain across short consonant gaps.
            // For a longer gap, limit recovery to 3.5 dB above playback.
            chime_floor_ = pause - resume_frames_ <= short_gap
                ? pending_gain_ : std::min(pending_gain_, 1.5f * unboosted_gain_);
            resume_frames_ = 0;
        }
    }
    // A command can start in the quiet tail of a cleaned cue. Keep the
    // gain at its onset through the first phrase, so leaving playback
    // doesn't add manual or automatic boost halfway through a word.
    if (cue && !in_chime_) {
        cue_quiet_frames_ = 0;
        late_voice_frames_ = 0;
    }
    if (cue && cue_quiet_frames_ < pause) {
        cue_quiet_frames_ = rms < kMinVoiceRms ? cue_quiet_frames_ + 1 : 0;
    } else if (cue && !late_voice_frames_ && rms >= std::max(kMinVoiceRms, noise_rms_ * 2.2f)) {
        late_voice_limit_ = applied_gain_;
        late_voice_frames_ = 100;
    }
    in_chime_ = cue;
    float start = Update(rms, peak, playback_active);
    if (late_voice_frames_) {
        if ((playback_active && !cue) || (!cue && !hold_frames_ && !onset_frames_)) {
            late_voice_frames_ = 0;
        } else {
            --late_voice_frames_;
            start = std::min(start, late_voice_limit_);
            applied_gain_ = std::min(applied_gain_, late_voice_limit_);
        }
    }
    const float step = (applied_gain_ - start) / kFrameSamples;
    for (std::size_t i = 0; i < length; ++i) {
        const float gain = start + step * (i + 1);
        output[i] = static_cast<std::int16_t>(
            std::lround(input[i] * input_scale * gain * kPcmScale));
    }
}

float GainControl::Process(std::int16_t* pcm, std::size_t count, bool playback_active) noexcept {
    for (std::size_t offset = 0; offset < count; offset += kFrameSamples) {
        const auto length = std::min(kFrameSamples, count - offset);
        ProcessBlock(pcm + offset, length, 1.f / kPcmScale, playback_active, pcm + offset);
    }
    return applied_gain_;
}

float GainControl::Process(const std::array<float, kFrameSamples>& input,
                           bool playback_active, PcmFrame& output, bool cleaned_chime, bool cue_render) noexcept {
    ProcessBlock(input.data(), input.size(), 1.f, playback_active, output.data(), cleaned_chime, cue_render);
    return applied_gain_;
}

}  // namespace tr_afe
