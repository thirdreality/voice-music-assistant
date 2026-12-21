#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <span>
#include <vector>

namespace lva::audio::external_speech {

// HA has already segmented this utterance. Only estimate the usable
// margins and input scale here. The live microphone has its own VAD.
inline constexpr int kSampleRate = 16000;
inline constexpr int kFrame = kSampleRate / 100;
inline constexpr std::size_t kLead = kSampleRate / 5;
inline constexpr std::size_t kTail = kSampleRate / 4;

struct Activity {
    std::size_t start = 0;
    std::size_t end = 0;
    bool confirmed = false;
    float scale = 0.f;
};

inline std::vector<float> FrameLevels(std::span<const std::int16_t> pcm) {
    std::vector<float> rms(pcm.size() / kFrame);
    for (std::size_t i = 0; i < rms.size(); ++i) {
        float energy = 0;
        for (int j = 0; j < kFrame; ++j) {
            const float sample = pcm[i * kFrame + j];
            energy += sample * sample;
        }
        rms[i] = std::sqrt(energy / kFrame);
    }
    return rms;
}

// If there is a second onset, a repeated word may have been intentional.
// Only inspect short, single-segment uploads that hit a decoder limit.
inline bool SingleBurst(std::span<const std::int16_t> pcm) {
    constexpr std::size_t window = 3;  // 30 ms
    auto power = FrameLevels(pcm);
    if (power.size() < 3 * window) return false;
    // AGC can keep the detector active in quiet margins. Measure the
    // frames within 20 dB of peak RMS before pooling, so overlapping
    // windows don't extend a one-second recording into its padding.
    const float level = *std::max_element(power.begin(), power.end());
    if (level == 0.f) return false;
    const auto audible = [level](float rms) { return rms >= level * 0.1f; };
    const auto first = std::find_if(power.begin(), power.end(), audible);
    const auto end = std::find_if(power.rbegin(), power.rend(), audible).base();
    if (end - first > kSampleRate / kFrame) return false;
    // Replace frame levels with sliding-window energies in place.
    for (std::size_t i = 0; i + window <= power.size(); ++i) {
        float energy = 0.f;
        for (std::size_t j = i; j < i + window; ++j) energy += power[j] * power[j];
        power[i] = energy;
    }
    power.resize(power.size() - window + 1);
    const float peak = *std::max_element(power.begin(), power.end());
    // Three non-overlapping windows. Each syllable must reach 20% of
    // peak RMS and the dip must be at least 12 dB below both syllables.
    const float floor = peak / 25.f;
    float left = 0.f, dip = peak;
    for (std::size_t i = window; i + window < power.size(); ++i) {
        left = std::max(left, power[i - window]);
        if (left > floor && left > 16.f * power[i]) dip = std::min(dip, power[i]);
        const float right = power[i + window];
        if (right > floor && right > 16.f * dip) return false;
    }
    return true;
}

// The marker is in 10 ms frames and only valid for an exact local match.
inline std::size_t AfterWake(std::span<const std::int16_t> pcm, std::size_t marker) {
    if (marker < 4 || marker > 40) return 0;
    // Never discard any pre-roll for a joined command. Require a
    // decayed wake syllable and a sustained pause after the marker.
    const auto levels = FrameLevels(pcm.first(std::min<std::size_t>(pcm.size(), 3 * kSampleRate)));
    constexpr std::size_t lead = 80;  // require an 800 ms pause
    if (levels.size() < marker + lead + 5) return 0;
    const auto end = levels.begin() + marker;
    const float peak = *std::max_element(levels.begin(), end);
    // A short quiet prefix contains no clear wake syllable to remove.
    // Keep its timing intact for the decoder's own activity detector.
    if (peak <= 96.f) return 0;
    if (levels.front() < peak * 0.2f || *std::max_element(end - 2, end) > peak * 0.25f)
        return 0;
    // Keep a second word starting inside the pre-roll.
    int quiet = 0;
    for (auto it = levels.begin(); it != end; ++it) {
        if (quiet >= 4 && *it > 96.f) return 0;
        quiet = *it <= 96.f ? quiet + 1 : 0;
    }
    for (std::size_t i = marker; i + 5 <= levels.size(); ++i) {
        const auto start = levels.begin() + i;
        // A quiet but sustained first syllable can stay below the onset
        // threshold. Never cut through it to reach a louder second word.
        if (levels[i] >= 64.f && i + 10 <= levels.size() &&
            std::count_if(start, start + 10, [](float r) { return r >= 64.f; }) >= 8 &&
            i < marker + lead) return 0;
        if (levels[i] < 96.f) continue;
        if (std::count_if(start, start + 5, [](float r) { return r >= 96.f; }) < 3) continue;
        if (i < marker + lead) return 0;
        return std::min(i - lead, marker + 40) * kFrame;
    }
    return 0;
}

// Only a retry may move the leading boundary of a joined command.
// The raw channel leads the processed track by 34 ms (20 ms spatial
// processing, 8 ms AEC and 6 ms suppression). Keep the full tail.
inline std::vector<float> RetryInput(std::span<const std::int16_t> raw, std::size_t voice_end) {
    constexpr std::size_t delay = kSampleRate * 34 / 1000;
    constexpr std::size_t start = 8 * kFrame - delay;
    constexpr std::size_t lead = 16 * kFrame;
    const std::size_t end = voice_end + kTail - delay;
    if (voice_end < 60 * kFrame || end > raw.size()) return {};
    const auto samples = raw.subspan(start, end - start);
    int peak = 0;
    for (auto sample : samples) peak = std::max(peak, std::abs(int(sample)));
    if (peak < 32 || peak >= 32767) return {};
    std::vector<float> retry(std::max<std::size_t>(kSampleRate, lead + samples.size()));
    // A paired mic bypasses the frontend high-pass. When low frequencies
    // dominate, try the high-passed mic instead, within the same one-retry
    // budget. Prime the one-pole filter (~80 Hz) before the retained audio.
    float low = raw[0];
    float filtered_peak = 0.f;
    double power = 0, filtered_power = 0;
    for (std::size_t i = 0; i < end; ++i) {
        const float value = raw[i];
        low += (value - low) / 32.f;
        if (i < start) continue;
        const float high = value - low;
        retry[lead + i - start] = high;
        filtered_peak = std::max(filtered_peak, std::abs(high));
        power += value * value;
        filtered_power += high * high;
    }
    if (filtered_power < 0.5 * power && filtered_peak >= 32.f) {
        const float scale = 12000.f / (32768.f * filtered_peak);
        for (float& sample : retry) sample *= scale;
        return retry;
    }
    const float scale = 12000.f / (32768.f * peak);
    std::transform(samples.begin(), samples.end(), retry.begin() + lead,
                   [scale](auto sample) { return sample * scale; });
    return retry;
}

// Require at least 60 ms of supporting frames inside a short window.
inline bool Sustained(std::span<const float> levels, float gate, std::size_t window) {
    int active = 0;
    for (std::size_t i = 0; i < levels.size(); ++i) {
        active += levels[i] >= gate;
        if (i >= window) active -= levels[i - window] >= gate;
        if (active >= 6) return true;
    }
    return false;
}

inline Activity Detect(std::span<const std::int16_t> pcm, std::span<const float> rms) {
    constexpr std::size_t kWindowFrames = 5;
    if (rms.size() < kWindowFrames) return {};
    std::vector<float> sorted(rms.begin(), rms.end());
    const auto floor = sorted.begin() + sorted.size() * 15 / 100;
    std::nth_element(sorted.begin(), floor, sorted.end());
    const float background = *floor;
    // Require three active frames in 50 ms, at least 5 dB above the
    // measured background. An isolated click cannot start a decode.
    const auto bounds = [&](float minimum) {
        const float gate = std::max(minimum, background * 1.75f);
        Activity speech;
        int active = 0;
        for (std::size_t i = 0; i < rms.size(); ++i) {
            active += rms[i] >= gate;
            if (i >= kWindowFrames) active -= rms[i - kWindowFrames] >= gate;
            if (active < 3) continue;
            if (!speech.confirmed) speech.start = (i - 2) * kFrame;
            speech.confirmed = true;
            speech.end = (i - 1) * kFrame;
        }
        return speech;
    };
    auto speech = bounds(9.f);
    if (!speech.confirmed) {
        // A tightly-trimmed single-word clip (< 400 ms) can contain no quiet
        // margins, causing the 15th-percentile floor to measure speech itself.
        // Confirm it only when it has clear speech-level energy and modulation
        // (steady hum or room noise stays flat and is still rejected).
        const float max_rms = *std::max_element(rms.begin(), rms.end());
        if (rms.size() <= 40 && max_rms >= 1000.f && max_rms >= background * 1.5f) {
            speech.confirmed = true;
            speech.start = 0;
            speech.end = pcm.size();
        } else {
            return {};
        }
    }

    int peak = 0;
    for (auto sample : pcm) peak = std::max(peak, std::abs(int(sample)));
    if (peak < 32) return {};
    // Sensor noise can briefly cross the low gate repeatedly over a
    // long margin. Anchor to the louder core, but keep local clusters
    // of weak frames on either side (including words after a pause).
    if (background >= 9.f) {
        const auto core = bounds(background * 4.f);
        if (core.confirmed && core.end >= core.start + kLead) {
            const float gate = background * 1.75f;
            // Look inside the retained margins as well, so a weak
            // syllable straddling a proposed cut can veto it.
            constexpr auto tail_overlap = 4 * kFrame;
            // A noisy onset is less precise than a clean one. Keep half
            // a second of context including the decoder's usual lead.
            constexpr auto extra_lead = 30 * kFrame;
            if (speech.start + kLead + extra_lead < core.start &&
                !Sustained(rms.first((core.start - kLead) / kFrame), gate, 20))
                speech.start = core.start - extra_lead;
            if (core.end + kTail < speech.end &&
                !Sustained(rms.subspan((core.end + kTail - tail_overlap) / kFrame), gate, 20)) {
                speech.end = core.end;
                // At sample zero the decoder pads the missing lead.
                // Keep the same padding as for a clean short utterance.
                if (core.start <= kLead) speech.start = core.start;
            }
        }
    }
    // AGC can lift the noise floor again after a loud short command.
    // The quietest frames then underestimate the room level, keeping
    // the encoder busy long after the last syllable. Use a robust loud
    // level (not a single peak), and never move the leading boundary.
    if (speech.end > kSampleRate && pcm.size() <= 4 * kSampleRate) {
        const auto loud = sorted.begin() + sorted.size() * 9 / 10;
        std::nth_element(sorted.begin(), loud, sorted.end());
        if (*loud >= std::max(320.f, 48.f * background)) {
            const auto core = bounds(std::min(96.f, *loud / 16.f));
            constexpr std::size_t guard = 20 * kFrame;
            if (core.confirmed && core.end >= speech.start + kLead &&
                core.end + guard + 2 * kTail < speech.end) {
                // Preserve weak words after a pause. A brief noise spike
                // alone must not extend the tail.
                const auto late = bounds(std::min(48.f, std::max(background * 3.f, *loud / 24.f)));
                // Leave 200 ms in addition to kTail and round up to 50 ms
                // blocks so a marginal frame doesn't move every decode.
                constexpr std::size_t step = 5 * kFrame;
                const auto end = (core.end + guard + step - 1) / step * step;
                const auto tail = rms.subspan((end + kTail - 4 * kFrame) / kFrame);
                // A fractional change in the floor should not move the end
                // by hundreds of milliseconds. Round down to a whole PCM
                // count so marginal speech can still veto the cut.
                const float gate = std::clamp(std::floor(4.f * background), 9.f, 32.f);
                if (late.end <= end && !Sustained(tail, gate, 10)) speech.end = end;
            }
        }
    }
    // On quiet, low-level input preserve weak consonants near confirmed
    // speech. Distant noise must not pull the margins across a long pause.
    const bool quiet = peak < 1200 && background < 5.f;
    if (quiet) {
        const auto edges = bounds(4.f);
        constexpr std::size_t kExtra = kSampleRate / 5;
        if (edges.start + kExtra >= speech.start) speech.start = edges.start;
        if (edges.end <= speech.end + kExtra) speech.end = edges.end;
    }
    // Target -18 dBFS active-frame RMS (90th percentile within detected
    // speech) with peak protection so a brief plosive or click does not
    // suppress the entire command into a low-SNR floor.
    const std::size_t first_frame = speech.start / kFrame;
    const std::size_t last_frame = std::min(rms.size(), speech.end / kFrame);
    float target_scale = 12000.f / peak;
    if (last_frame > first_frame) {
        std::vector<float> active_rms(rms.begin() + first_frame, rms.begin() + last_frame);
        const auto p90 = active_rms.begin() + (active_rms.size() * 9) / 10;
        std::nth_element(active_rms.begin(), p90, active_rms.end());
        if (*p90 > 16.f) {
            constexpr float kTargetRms = 4125.f;  // -18 dBFS in int16 units
            target_scale = std::min(kTargetRms / *p90, 28000.f / peak);
        }
    }
    speech.scale = std::clamp(target_scale, 1.f, quiet ? 24.f : 16.f) / 32768.f;
    return speech;
}

namespace detail {

// Frame offsets refer to the original upload, including pre-roll.
inline void FadeWake(std::vector<std::int16_t>& pcm, std::size_t first, int ramp_frames) {
    const auto start = first * kFrame;
    const auto ramp = ramp_frames * kFrame;
    std::fill_n(pcm.begin(), start, 0);
    for (int i = 0; i < ramp; ++i) {
        auto& sample = pcm[start + i];
        sample = static_cast<std::int16_t>(std::lround(sample * float(i) / ramp));
    }
}

// A word spoken before the detector fires can finish in a pause
// near the marker. Do not erase it with the wake. Compare sustained
// 60 ms peaks so a single vowel split across frames remains audible.
inline bool LouderOnset(std::span<const float> wake) {
    const auto peak_power = [](std::span<const float> part) {
        float peak = 0.f;
        for (std::size_t i = 0; i + 6 <= part.size(); ++i) {
            float power = 0.f;
            for (float x : part.subspan(i, 6)) power += x * x;
            peak = std::max(peak, power);
        }
        return peak;
    };
    // Require speech-level energy and a 6 dB increase over the
    // opening 120 ms, all within the first 300 ms.
    const float later = peak_power(wake.subspan(12));
    return later >= 6.f * 320.f * 320.f && later > 4.f * peak_power(wake.first(12));
}

// A pause can follow the first command word, especially when the
// user starts before the detector fires. Look for 50 ms of sustained
// wideband speech during the last 100 ms before the gap search.
// First differences distinguish consonants from a fading vowel.
inline bool SpeechBeforeGap(std::span<const std::int16_t> pcm, std::span<const float> frames) {
    int active = 0;
    for (std::size_t i = 20; i < 30; ++i) {
        if (frames[i] < 320.f) {
            active = 0;
            continue;
        }
        const auto frame = pcm.subspan(i * kFrame, kFrame);
        float energy = 0.f;
        for (std::size_t j = 1; j < frame.size(); ++j) {
            const float diff = frame[j] - frame[j - 1];
            energy += diff * diff;
        }
        // The derivative must clear the noise floor and be within
        // 12 dB of the signal itself.
        const float limit = std::max(160.f, frames[i] * 0.25f);
        active = energy >= (kFrame - 1) * limit * limit ? active + 1 : 0;
        if (active >= 5) return true;
    }
    return false;
}

// Use a boundary near the marker only if speech on both sides
// can be separated with a clear gap.
inline bool SoftenSeparatedWake(std::vector<std::int16_t>& pcm, std::span<const float> frames,
                                std::size_t marker) {
    const auto wake = frames.first(30);
    const float peak = *std::max_element(wake.begin(), wake.end());
    // A fully paired short upload can contain only a wake syllable.
    // Require quiet from 50 ms before the marker through at least
    // 800 ms afterwards, including any residual chime.
    const bool isolated = pcm.size() <= 160 * kFrame && frames.size() >= marker + 80 &&
        *std::max_element(frames.begin() + marker - 5, frames.end()) < std::min(64.f, peak * 0.2f);
    const float onset_level = isolated ? 160.f : 320.f;
    if (!Sustained(wake, onset_level, 10)) return false;
    const auto voice = Detect(pcm, frames);
    if (!voice.confirmed || voice.start >= 10 * kFrame || (!isolated && voice.end < 60 * kFrame))
        return false;

    // A short upload is verified through at most 1.6 s by WakePrefix.
    // Never let later, unpaired audio relax the onset or gap checks.
    const auto verified = frames.first(std::min<std::size_t>(frames.size(), 160));
    const bool longer = pcm.size() > 3 * kSampleRate || voice.end > 120 * kFrame;
    const bool ongoing = longer && verified.size() > 120 &&
                         Sustained(verified.subspan(120), 96.f, 10);
    const std::size_t gap = ongoing ? 3 : 5;
    const std::size_t earliest = marker - 10;
    std::size_t latest = ongoing ? marker - 6 : earliest;

    // Protect any new onset before the end of the fade. A command may
    // begin immediately after the first usable gap, even before wake.
    const auto onset = std::find_if(wake.begin(), wake.end(),
                                    [onset_level](float r) { return r >= onset_level; });
    int quiet = 0;
    for (auto it = onset; it < frames.begin() + 35; ++it) {
        if (quiet >= 4 && *it >= 96.f) {
            if (it < frames.begin() + earliest + gap) return false;
            latest = earliest;  // no search past the onset
            break;
        }
        quiet = *it < 96.f ? quiet + 1 : 0;
    }
    if (isolated) {
        // Keep 130 ms of pre-roll and the full response. A quiet
        // reply must still reach the decoder's own activity detector.
        FadeWake(pcm, 23, 4);
        return true;
    }
    if (longer) {
        // With sustained speech on both sides of 1.2 s, AGC can lift
        // the intervening floor. Require 30 ms at least 14 dB below the
        // wake, bounded in absolute level. Otherwise keep the strict
        // 50 ms check at the original position.
        const auto after = verified.subspan(marker);
        const auto command = after.first(std::min<std::size_t>(ongoing ? 60 : 40, after.size()));
        if (!Sustained(command, 96.f, 10)) return false;
        // The last wake syllable may stay loud all the way to the
        // marker. Confirm a 30 ms drop within the next 120 ms and a
        // separate onset. The boundary is ambiguous, so preserve the
        // entire second half of the pre-roll, including overlapping words.
        const auto tail = verified.subspan(marker - 10, 10);
        if (ongoing && *std::min_element(tail.begin(), tail.end()) >= 320.f) {
            const float floor = std::min(160.f, peak * 0.18f);
            int low = 0;
            for (std::size_t i = 0; i < 12; ++i) {
                low = after[i] <= floor ? low + 1 : 0;
                if (low < 3) continue;
                if (!Sustained(command.subspan(i + 1), 96.f, 10)) break;
                FadeWake(pcm, 16, 4);
                return true;
            }
        }
        const float limit = ongoing ? std::min(320.f, peak * 0.2f) : std::min(96.f, peak * 0.12f);
        // Follow the decaying syllable for at most 40 ms. Never cross a
        // loud onset. The 10 ms ramp ends at least 50 ms before wake.
        std::size_t first = earliest;
        for (;;) {
            const auto window = verified.subspan(first, gap);
            const float high = *std::max_element(window.begin(), window.end());
            if (high <= limit) break;
            // An uneven noise floor may lift one 10 ms frame. Use
            // the full gap's RMS only at the original boundary, where
            // the ramp cannot move further into a possible command.
            if (ongoing && first == earliest && high <= std::min(320.f, peak * 0.25f)) {
                float power = 0.f;
                for (float level : window) power += level * level;
                if (power <= limit * limit * gap) break;
            }
            if (first == latest || high > peak * 0.75f) return false;
            ++first;
        }
        // A later valley is unsafe here. The caller may still find
        // a short decay that preserves the overlapping word.
        if (ongoing && SpeechBeforeGap(pcm, frames)) return false;
        FadeWake(pcm, first, 1);
        return true;
    }
    const auto dip = frames.subspan(marker - 5, 5);
    if (!Sustained(frames.subspan(marker, 20), 96.f, 10) ||
        *std::max_element(dip.begin(), dip.end()) > 0.25f * peak) return false;
    constexpr int start = 20 * kFrame;
    constexpr int fade = 15 * kFrame;
    for (int i = 0; i < start + fade; ++i) {
        const float gain = std::max(0.03f, float(i - start) / fade);
        pcm[i] = static_cast<std::int16_t>(std::lround(pcm[i] * gain));
    }
    return true;
}

// An early wake syllable may have decayed without a clear gap near
// the detector marker. Use only the first 200 ms to establish the drop.
inline bool SoftenEarlyWake(std::vector<std::int16_t>& pcm, std::span<const float> frames) {
    const auto early = frames.first(20);
    const auto onset = std::find_if(early.begin(), early.end(), [](float x) { return x >= 320.f; });
    if (onset >= early.begin() + 6 || !Sustained(early, 320.f, 10)) return false;

    // Protect a separate onset anywhere in the proposed fade.
    int quiet = 0;
    for (auto it = onset; it < frames.begin() + 25; ++it) {
        if (quiet >= 4 && *it >= 96.f) return false;
        quiet = *it < 96.f ? quiet + 1 : 0;
    }

    // Compare two non-overlapping 30 ms windows. Even the highest
    // level in the later window must be at least 3 dB below the lowest
    // in an earlier voiced window. A click or a single dip cannot qualify.
    float peak = 0.f;
    for (auto it = onset; it <= early.end() - 6; ++it) {
        peak = std::max(peak, *std::min_element(it, it + 3));
        const float limit = 0.7f * peak;
        if (peak < 320.f || *std::max_element(it + 3, it + 6) >= limit) continue;

        // A strong second syllable could already be the first word.
        // Restore unity 240 ms before detection unless the entire
        // following 100 ms stays below the same threshold.
        const auto next = frames.subspan(20, 10);
        if (*std::max_element(next.begin(), next.end()) < limit)
            FadeWake(pcm, 22, 3);
        else {
            // When speech continues at the marker, start restoring
            // the overlapping word earlier without shifting the end.
            const int ramp = Sustained(frames.subspan(40, 10), 96.f, 10) ? 6 : 4;
            FadeWake(pcm, 16 - ramp, ramp);
        }
        return true;
    }
    return false;
}

}  // namespace detail

// Only for a sample-matched local wake with the full 400 ms pre-roll.
// The timeline and at least the last 50 ms before the marker stay intact.
inline bool SoftenJoinedWake(std::vector<std::int16_t>& pcm, std::size_t marker) {
    if (marker != 40 || pcm.size() < 60 * kFrame || pcm.size() > 5 * kSampleRate) return false;
    const auto levels = FrameLevels(pcm);
    const auto frames = std::span<const float>(levels);
    if (detail::LouderOnset(frames.first(30))) return false;
    if (detail::SoftenSeparatedWake(pcm, frames, marker)) return true;
    // Require 800 ms of verified audio after the marker for the fallback.
    return frames.size() >= marker + 80 && detail::SoftenEarlyWake(pcm, frames);
}

inline std::size_t MinimumClip(std::size_t speech_samples) {
    return speech_samples <= 60 * kFrame ? 140 * kFrame : kSampleRate;
}

// Use the same margins as the first pass. A retry must never re-use
// the previous clip's energy estimate after changing its input.
inline std::vector<float> RetryClip(std::span<const std::int16_t> pcm, std::span<const float> levels,
                                    std::size_t latest_start) {
    const auto detected = Detect(pcm, levels);
    if (!detected.confirmed || detected.start > latest_start) return {};
    const auto begin = detected.start > kLead ? detected.start - kLead : 0;
    const auto pad = kLead + begin - detected.start;
    const auto end = std::min(pcm.size(), detected.end + kTail);
    const auto minimum = MinimumClip(detected.end - detected.start);
    std::vector<float> retry(std::max(minimum, pad + end - begin));
    std::transform(pcm.begin() + begin, pcm.begin() + end, retry.begin() + pad,
                   [scale = detected.scale](auto sample) { return sample * scale; });
    return retry;
}

// Only after a blank decode. AGC recovery can make a quiet room look
// active again. Require a strong onset and a long, low-level tail.
// Keep the entire lead-in and another 450 ms after the last phrase.
inline std::vector<float> QuietTailRetry(std::span<const std::int16_t> pcm) {
    if (pcm.size() < 2 * kSampleRate || pcm.size() > 4 * kSampleRate) return {};
    const auto levels = FrameLevels(pcm);
    const auto frames = std::span<const float>(levels);
    if (!Sustained(frames.first(40), 320.f, 10) ||
        !Sustained(frames.subspan(40), 320.f, 10)) return {};
    constexpr std::size_t window = 10;
    constexpr std::size_t margin = (kLead + kTail) / kFrame;
    std::size_t last = 0;
    int active = 0;
    for (std::size_t i = 0; i < levels.size(); ++i) {
        active += levels[i] >= 48.f;
        if (i >= window) active -= levels[i - window] >= 48.f;
        if (active >= 6) last = i + 1;
    }
    const auto end = last + margin;
    if (last < 60 || end + 50 > levels.size()) return {};
    return RetryClip(pcm.first(end * kFrame), frames.first(end), kLead);
}

// A pause after the wake can put the command entirely outside the
// short joined retry. Use the full verified pair with a fixed gain:
// the near-silent room must not pump the gain between syllables.
inline std::vector<float> DelayedRetry(std::span<const std::int16_t> raw) {
    if (raw.size() <= 3 * kSampleRate || raw.size() > 5 * kSampleRate) return {};
    constexpr int gain = 32;
    int peak = 0;
    for (const auto sample : raw) peak = std::max(peak, std::abs(int(sample)));
    if (peak < 16 || peak > 32767 / gain) return {};

    std::vector<std::int16_t> copy(kLead + raw.size());
    std::transform(raw.begin(), raw.end(), copy.begin() + kLead,
                   [](int sample) { return sample * gain; });
    const auto levels = FrameLevels(copy);
    // Only retry a delayed arrival. A continuous phrase through the wake
    // or background noise alone should not pay for a second long decode.
    const auto frames = std::span<const float>(levels).subspan(kLead / kFrame);
    // Inspect the 400 ms after the maximum 400 ms pre-roll. Require
    // a later burst within 12 dB of the peak and above the room floor.
    constexpr std::size_t marker = 40;
    const auto gap = frames.subspan(marker, marker);
    const float floor = *std::min_element(gap.begin(), gap.end());
    const float gate = std::max(3.f * floor, 0.25f * peak * gain);
    if (Sustained(gap, gate, 10) || !Sustained(frames.subspan(2 * marker), gate, 10)) return {};
    return RetryClip(copy, levels, copy.size());
}

// Only for a second attempt with an exact local 400 ms wake match.
// Keep the primary decode intact. Ease the wake syllable down, reaching
// unity 100 ms before the marker so an overlapping onset stays audible.
inline std::vector<float> JoinedRetry(std::span<const std::int16_t> pcm) {
    if (pcm.size() < 60 * kFrame || pcm.size() > 3 * kSampleRate) return {};
    // Require sustained energy both before and after the detector.
    // A lone click, a pause or a quiet start should keep its original level.
    const auto levels = FrameLevels(pcm.first(60 * kFrame));
    const auto frames = std::span<const float>(levels);
    if (!Sustained(frames.first(20), 96.f, 10) ||
        !Sustained(frames.last(20), 96.f, 10)) return {};
    std::vector<std::int16_t> copy(pcm.begin(), pcm.end());
    constexpr int ramp = 10 * kFrame;
    for (int i = 0; i < 3 * ramp; ++i) {
        const float gain = std::clamp(float(i - 2 * ramp) / ramp, 0.03f, 1.f);
        copy[i] = std::lround(copy[i] * gain);
    }

    return RetryClip(copy, FrameLevels(copy), 40 * kFrame);
}

}  // namespace lva::audio::external_speech
