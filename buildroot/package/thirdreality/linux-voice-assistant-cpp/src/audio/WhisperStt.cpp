#include "audio/WhisperStt.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <string_view>

#include <malloc.h>

#include "audio/ExternalSpeech.h"
#include "audio/WhisperTranscript.h"
#include "util/Log.h"
#include "whisper.h"

namespace lva::audio {

namespace {

constexpr const char* kTag = "WhisperStt";
constexpr int kSampleRate  = external_speech::kSampleRate;
constexpr int kFrameMs     = 10;
constexpr int kFrame       = kSampleRate * kFrameMs / 1000;
constexpr int kOnsetGapMs  = 30;
constexpr int kOnsetSlackMs = 100;
constexpr float kQuietRmsRatio = 0.5623413f;  // 5 dB below the normal gate.
constexpr float kQuietBackgroundRatio = 0.3548134f;  // 9 dB below the normal gate.
constexpr float kNormalSpeechPeakRms = 0.00707946f;  // -43 dBFS.
constexpr float kSteadyNoiseRatio = 1.35f;
constexpr float kOnsetNoiseRatio = 1.67f;
constexpr float kTailNoiseRatio = 1.25f;
constexpr int kQuietOnsetReductionMs = 40;

// Buffer caps for lva-whisper-memory.patch.
constexpr int kMinAudioCtx = 224;
constexpr int kMaxAudioCtx = 750;
constexpr int kMaxTextCtx  = 128;

void OnWhisperLog(ggml_log_level level, const char* text, void*) {
    if (level == GGML_LOG_LEVEL_ERROR) {
        LVA_LOGE(kTag, "%s", text);
    } else {
        LVA_LOGD(kTag, "%s", text);
    }
}

std::string Trim(const std::string& s) {
    const auto b = s.find_first_not_of(" \t\n");
    if (b == std::string::npos) return {};
    const auto e = s.find_last_not_of(" \t\n");
    return s.substr(b, e - b + 1);
}

// Stop a greedy loop only when the next word would start a fourth
// identical sentence. A different continuation must remain possible.
void StopSentenceLoop(whisper_context* ctx, whisper_state*, const whisper_token_data* tokens,
                      int count, float* logits, void* user_data) {
    // The first token is a timestamp. Never interrupt an unpunctuated list.
    if (count < 7 || (count - 1) % 3 || tokens[0].id < whisper_token_beg(ctx)) return;
    const int period = (count - 1) / 3;
    for (int i = 1; i <= period; ++i) {
        if (tokens[i].id != tokens[i + period].id ||
            tokens[i].id != tokens[i + 2 * period].id) return;
    }
    const std::string_view last(whisper_token_to_str(ctx, tokens[period].id));
    if (last != "." && last != "?" && last != "!" && last != "...") return;
    const auto end = whisper_token_eot(ctx);
    const auto repeat = tokens[1].id;
    if (repeat < end && logits[repeat] > logits[end] &&
        logits[repeat] == *std::max_element(logits, logits + end)) {
        logits[end] = logits[repeat] + 1.f;
        if (user_data) *static_cast<bool*>(user_data) = true;
    }
}

// Tiny Whisper may stop at the first instruction after a long pause.
// Only consider a full second of near silence with sustained audio on
// both sides. Never split ordinary hesitations or leading/trailing padding.
std::size_t PauseMidpoint(std::span<const float> rms) {
    constexpr std::size_t kMinPause = 1000 / kFrameMs;
    constexpr std::size_t kMinSide = 320 / kFrameMs;
    std::size_t previous = 0, active = 0, longest = 0, split = 0, before = 0;
    for (std::size_t i = 0; i < rms.size(); ++i) {
        if (rms[i] < 9.f) continue;
        const auto gap = i - previous;
        if (active >= kMinSide && gap > kMinPause && gap > longest) {
            longest = gap;
            split = previous * kFrame + gap * kFrame / 2;
            before = active;
        }
        previous = i;
        ++active;
    }
    return active - before >= kMinSide ? split : 0;
}

// An English transcript needs a letter or digit. Whisper can emit only
// punctuation or fragments of a music symbol for background noise.
bool IsNonSpeech(const std::string& t) {
    if (std::none_of(t.begin(), t.end(), [](unsigned char c) { return std::isalnum(c); })) {
        return true;
    }
    const char open = t.front();
    const char close = t.back();
    return (open == '[' && close == ']') || (open == '(' && close == ')') ||
           (open == '*' && close == '*');
}

// Scores are comparable only for the same short utterance and model.
// Ignore timestamps and control tokens. A short yes/no is too ambiguous
// to retry based on a single low-probability token.
struct Hypothesis {
    std::string text;
    int tokens = 0;
    float logprob = 0.f;
    float min_probability = 1.f;
    bool repeated = false;
    bool at_limit = false;

    bool Uncertain() const {
        // Avoid a second pass for a single weak token in a confident
        // sentence, or a uniformly plausible short reply.
        if (tokens < 3 || tokens > 12) return false;
        if (repeated) return min_probability < 0.3f && logprob < -0.95f;
        return min_probability < 0.2f && logprob < -0.85f;
    }
};

Hypothesis ReadHypothesis(whisper_context* ctx, whisper_state* state, bool score,
                          bool check_repeats, int max_tokens) {
    Hypothesis result;
    const int segments = whisper_full_n_segments_from_state(state);
    for (int i = 0; i < segments; ++i) {
        result.text += whisper_full_get_segment_text_from_state(state, i);
    }
    // The count includes the initial timestamp. A short decoder window
    // can end mid-word even if all preceding tokens were confident.
    result.at_limit = segments == 1 && max_tokens > 0 &&
                      whisper_full_n_tokens_from_state(state, 0) > max_tokens;
    if (!score) return result;

    // Repeated copies have artificially high token probabilities. Score
    // only the first complete phrase when the loop detector confirms it.
    std::size_t remaining = result.text.size();
    if (check_repeats) {
        const auto trimmed = Trim(result.text);
        const auto phrase = whisper_text::CollapseRepeats(
            trimmed, {.single_segment = true, .at_limit = result.at_limit});
        if (!phrase.empty() && phrase.size() < trimmed.size()) {
            remaining = result.text.find_first_not_of(" \t\n") + phrase.size();
            result.repeated = true;
        }
    }
    for (int i = 0; i < segments && remaining; ++i) {
        const int count = whisper_full_n_tokens_from_state(state, i);
        for (int j = 0; j < count && remaining; ++j) {
            const auto token = whisper_full_get_token_data_from_state(state, i, j);
            if (token.id >= whisper_token_eot(ctx)) continue;
            if (result.repeated) {
                const std::string_view piece = whisper_full_get_token_text_from_state(ctx, state, i, j);
                remaining -= std::min(remaining, piece.size());
            }
            result.min_probability = std::min(result.min_probability, token.p);
            result.logprob += token.plog;
            ++result.tokens;
        }
    }
    if (result.tokens) result.logprob /= result.tokens;
    return result;
}

// Exact loops already have an unambiguous shorter form. Reserve a
// larger encoder window for a fast, truncated loop that would survive
// normal post-processing. Repeated tokens inflate the mean score.
bool NeedsLoopRetry(const Hypothesis& first, std::span<const std::int16_t> pcm,
                    std::size_t speech_samples) {
    if (!first.at_limit || first.repeated ||
        !whisper_text::RepeatedTail(first.text, speech_samples / (kSampleRate / 1000))) return false;
    const auto text = Trim(first.text);
    return whisper_text::CollapseRepeats(text, {
        .single_segment = true,
        .at_limit = true,
        .short_reply = true,
        .single_burst = external_speech::SingleBurst(pcm),
    }) == text;
}

}  // namespace

WhisperStt::WhisperStt(Config config)
    : config_(std::move(config)),
      speech_rms_(std::pow(10.0f, config_.speech_dbfs / 20.0f)) {}

WhisperStt::~WhisperStt() { Stop(); }

bool WhisperStt::Start() {
    if (ctx_ != nullptr) return true;
    if (!std::filesystem::exists(config_.model_path)) {
        LVA_LOGE(kTag, "model missing: %s", config_.model_path.c_str());
        return false;
    }
    whisper_log_set(&OnWhisperLog, nullptr);

    // Read by whisper_init_state(); see lva-whisper-memory.patch.
    const std::string audio_cap = std::to_string(kMaxAudioCtx);
    const std::string text_cap  = std::to_string(kMaxTextCtx);
    setenv("WHISPER_MAX_AUDIO_CTX", audio_cap.c_str(), 1);
    setenv("WHISPER_MAX_TEXT_CTX", text_cap.c_str(), 1);
    setenv("WHISPER_MAX_PROMPT_TOKENS", "16", 1);

    whisper_context_params cparams = whisper_context_default_params();
    cparams.use_gpu    = false;
    cparams.flash_attn = false;
    // mmap needs a model from align-ggml-model.py; a stock one is copied.
    ctx_ = whisper_init_from_file_mmap_no_state(config_.model_path.c_str(),
                                                cparams);
    if (ctx_ == nullptr) {
        LVA_LOGW(kTag, "model is not mmap-aligned; loading a heap copy");
        ctx_ = whisper_init_from_file_with_params_no_state(
            config_.model_path.c_str(), cparams);
    }
    if (ctx_ == nullptr) {
        LVA_LOGE(kTag, "failed to load %s", config_.model_path.c_str());
        return false;
    }
    // Fail at startup, not on the first utterance, if state allocation fails.
    whisper_state* probe = whisper_init_state(ctx_);
    if (probe == nullptr) {
        LVA_LOGE(kTag, "failed to allocate decoder state");
        whisper_free(ctx_);
        ctx_ = nullptr;
        return false;
    }
    whisper_free_state(probe);
    malloc_trim(0);
    LVA_LOGI(kTag, "started (model=%s, threads=%d)",
             config_.model_path.c_str(), config_.num_threads);
    return true;
}

void WhisperStt::Stop() {
    if (state_ != nullptr) whisper_free_state(state_);
    if (ctx_ != nullptr) whisper_free(ctx_);
    state_ = nullptr;
    ctx_   = nullptr;
    malloc_trim(0);
}

void WhisperStt::Reset() {
    audio_.clear();
    audio_.shrink_to_fit();
    frame_energy_ = 0.f;
    frame_samples_ = 0;
    background_count_ = 0;
    background_rms_ = 0.0f;
    background_ = Background::kNormal;
    normal_ = {};
    quiet_ = {};
    guard_wake_chime_ = true;
    elapsed_ms_ = 0;
    final_ = false;
    text_.clear();
}

void WhisperStt::BeginUtterance(bool guard_wake_chime) {
    Reset();
    guard_wake_chime_ = guard_wake_chime;
}

void WhisperStt::VoiceActivity::Update(float level, float threshold,
                                       std::size_t frame_end, int onset_ms) {
    constexpr std::size_t kOnsetGap = kOnsetGapMs * kSampleRate / 1000;
    const auto onset_window = static_cast<std::size_t>(
        (onset_ms + kOnsetSlackMs) * kSampleRate / 1000);
    if (level < threshold) {
        if (!confirmed && frame_end - end > kOnsetGap) onset_duration_ms = 0;
        return;
    }

    if (!confirmed) {
        // Allow short unvoiced gaps inside a bounded onset window.
        if (onset_duration_ms == 0 || frame_end - start > onset_window) {
            start = frame_end - kFrame;
            onset_duration_ms = 0;
            peak = 0.0f;
        }
        onset_duration_ms += kFrameMs;
        confirmed = onset_duration_ms >= onset_ms;
    }
    peak = std::max(peak, level);
    end = frame_end;
}

void WhisperStt::ProfileBackground(float rms) {
    if (background_count_ == background_frames_.size()) return;
    background_frames_[background_count_++] = rms;
    if (background_count_ < background_frames_.size()) return;

    // The lower quintile discounts the wake chime and transients.
    const auto low = background_frames_.begin() + background_frames_.size() / 5;
    std::nth_element(background_frames_.begin(), low, background_frames_.end());
    background_rms_ = *low;
    if (background_rms_ <= speech_rms_ * kQuietBackgroundRatio) {
        background_ = Background::kQuiet;
    } else if (background_rms_ >= speech_rms_) {
        const auto typical = background_frames_.begin() + background_frames_.size() * 3 / 5;
        std::nth_element(low + 1, typical, background_frames_.end());
        if (*typical <= background_rms_ * kSteadyNoiseRatio) {
            background_ = Background::kSteadyNoise;
        }
    }
}

const WhisperStt::VoiceActivity& WhisperStt::SelectActivity() const {
    if (background_ == Background::kNormal) return normal_;
    if (background_ == Background::kSteadyNoise) {
        // Require a rise over the noise floor. Once confirmed, retain the
        // wider audio boundaries so quieter words can reach the decoder.
        return quiet_.confirmed && normal_.confirmed ? normal_ : quiet_;
    }
    if (normal_.confirmed && (!quiet_.confirmed || normal_.peak >= kNormalSpeechPeakRms)) {
        return normal_;
    }
    return quiet_;
}

void WhisperStt::AcceptWaveform(const std::int16_t* pcm, std::size_t n) {
    if (ctx_ == nullptr || final_) return;

    const float quiet_rms = speech_rms_ * kQuietRmsRatio;
    const int quiet_onset_ms = std::max(kFrameMs, config_.min_speech_ms - kQuietOnsetReductionMs);
    for (std::size_t i = 0; i < n; ++i) {
        const float s = static_cast<float>(pcm[i]) / 32768.0f;
        audio_.push_back(s);
        frame_energy_ += s * s;
        if (++frame_samples_ < kFrame) continue;

        const float rms = std::sqrt(frame_energy_ / kFrame);
        frame_energy_ = 0.f;
        frame_samples_ = 0;
        elapsed_ms_ += kFrameMs;

        ProfileBackground(rms);
        if (!guard_wake_chime_ || elapsed_ms_ > config_.ignore_head_ms) {
            normal_.Update(rms, speech_rms_, audio_.size(), config_.min_speech_ms);
            if (background_ != Background::kNormal) {
                const float noise_ratio = quiet_.confirmed ? kTailNoiseRatio : kOnsetNoiseRatio;
                const float quiet_gate = std::max(quiet_rms, background_rms_ * noise_ratio);
                quiet_.Update(rms, quiet_gate, audio_.size(), quiet_onset_ms);
            }
        }

        const auto& activity = SelectActivity();
        if (activity.confirmed) {
            // In steady noise the absolute gate keeps quiet words in the
            // decode window. Use the noise-relative gate to end the turn.
            const auto last_voice = background_ == Background::kSteadyNoise
                ? quiet_.end : activity.end;
            const auto silence_ms = static_cast<int>(
                (audio_.size() - last_voice) * 1000 / kSampleRate);
            if (silence_ms >= config_.trailing_silence_ms) {
                Transcribe();
                return;
            }
        } else if (elapsed_ms_ >= config_.no_speech_timeout_ms) {
            LVA_LOGI(kTag, "no speech within %d ms",
                     config_.no_speech_timeout_ms);
            text_.clear();
            final_ = true;
            return;
        }
    }
}

void WhisperStt::InputFinished() {
    if (ctx_ == nullptr || final_) return;
    if (SelectActivity().confirmed) {
        Transcribe();
    } else {
        text_.clear();
        final_ = true;
    }
}

bool WhisperStt::DecodeExternal(const std::vector<std::int16_t>& pcm, std::atomic<bool>& cancelled,
                                bool playing, std::string& result,
                                std::span<const std::int16_t> raw) {
    result.clear();
    if (pcm.size() > kMaxExternalSamples || cancelled) return false;

    // HA owns the utterance boundaries. Use 10 ms energy frames to find
    // quiet margins without letting a loud click set the noise floor.
    const auto samples = std::span<const std::int16_t>(pcm);
    const auto rms = external_speech::FrameLevels(samples);
    const auto levels = std::span<const float>(rms);
    const auto pause = PauseMidpoint(levels);
    if (!pause) return DecodeClip(samples, levels, cancelled, playing, result, true, raw);

    // Keep both parts of one Assist request. Publish nothing if either
    // decode was interrupted, and never split a second time.
    std::string first, second;
    if (!DecodeClip(samples.first(pause), levels.first(pause / kFrame), cancelled, playing, first))
        return false;
    // A pause midpoint can fall between frame boundaries. Anchor the
    // second energy profile to the start of its own PCM.
    const auto tail = samples.subspan(pause);
    if (cancelled || !DecodeClip(tail, external_speech::FrameLevels(tail), cancelled, playing, second))
        return false;
    result = first;
    if (!first.empty() && !second.empty()) result += ' ';
    result += second;
    return true;
}

bool WhisperStt::DecodeClip(std::span<const std::int16_t> pcm, std::span<const float> rms,
                            std::atomic<bool>& cancelled, bool playing, std::string& result,
                            bool allow_retry, std::span<const std::int16_t> raw) {
    if (cancelled) return false;
    const auto detected = external_speech::Detect(pcm, rms);
    if (!detected.confirmed) return true;
    if (cancelled || !Start()) return false;
    BeginUtterance(false);
    VoiceActivity speech;
    speech.confirmed = true;
    speech.start = detected.start;
    speech.end = detected.end;
    audio_.reserve(pcm.size());
    for (auto sample : pcm) audio_.push_back(sample * detected.scale);
    const bool ok = Transcribe(&speech, &cancelled, playing, allow_retry, raw, pcm);
    result = text_;
    Reset();
    return ok && !cancelled;
}

bool WhisperStt::Transcribe(const VoiceActivity* external, std::atomic<bool>* cancelled,
                            bool playing, bool allow_retry, std::span<const std::int16_t> raw,
                            std::span<const std::int16_t> pcm) {
    final_ = true;

    // Local capture needs the full wake guard. Segmented input only needs
    // room for soft consonants and a little trailing context for Whisper.
    const auto pre = external ? external_speech::kLead
                              : static_cast<std::size_t>(config_.pre_roll_ms) * kSampleRate / 1000;
    const auto post = static_cast<std::size_t>(external ? external_speech::kTail : kSampleRate / 5);
    const auto& activity = external ? *external : SelectActivity();
    const std::size_t begin = activity.start > pre ? activity.start - pre : 0;
    const std::size_t end = std::min(audio_.size(), activity.end + post);
    if (end <= begin) {
        text_.clear();
        return true;
    }
    constexpr std::size_t kMaxClip =
        static_cast<std::size_t>(kMaxAudioCtx - 64) * kSampleRate / 50;
    const std::size_t clip_begin = (end - begin > kMaxClip) ? end - kMaxClip : begin;
    std::size_t clip_length = end - clip_begin;
    // HA can send speech starting at sample zero. Pad the onset there and
    // for immediate local replies that still fit the one-second minimum.
    constexpr std::size_t kShortReplyLead = external_speech::kLead;
    std::size_t padded_lead = 0;
    if (!guard_wake_chime_ && clip_begin == 0 && activity.start < kShortReplyLead &&
        (external || clip_length + kShortReplyLead <= kSampleRate)) {
        padded_lead = kShortReplyLead - activity.start;
        audio_.insert(audio_.begin(), padded_lead, 0.f);
        clip_length += padded_lead;
    }
    // A single short command can loop before Tiny predicts an end
    // timestamp. Pad the tail in memory without waiting for more audio
    // or moving the first syllable. Keep longer phrases unchanged.
    const std::size_t minimum = external
        ? external_speech::MinimumClip(activity.end - activity.start) : kSampleRate;
    const auto clip_samples = std::max(clip_length, minimum);
    if (clip_samples > clip_length) {
        audio_.resize(clip_begin + clip_length);
        audio_.resize(clip_begin + clip_samples, 0.f);
    }
    // Local capture does not go through external_speech::Detect(). Normalize
    // active speech toward -18 dBFS with peak protection so Whisper sees a
    // consistent input level at both close and far range.
    if (!external && clip_length >= static_cast<std::size_t>(kFrame)) {
        const std::size_t frames = clip_length / kFrame;
        std::vector<float> frame_rms;
        frame_rms.reserve(frames);
        float peak = 0.f;
        for (std::size_t f = 0; f < frames; ++f) {
            float energy = 0.f;
            const std::size_t base = clip_begin + f * kFrame;
            for (int j = 0; j < kFrame; ++j) {
                const float v = audio_[base + j];
                energy += v * v;
                peak = std::max(peak, std::abs(v));
            }
            frame_rms.push_back(std::sqrt(energy / kFrame));
        }
        if (peak > 1e-4f && !frame_rms.empty()) {
            const auto p90 = frame_rms.begin() + (frame_rms.size() * 9) / 10;
            std::nth_element(frame_rms.begin(), p90, frame_rms.end());
            const float active_rms = *p90;
            if (active_rms > 1e-4f) {
                constexpr float kTargetRms = 0.12589254f;  // -18 dBFS
                const float scale = std::min({kTargetRms / active_rms, 0.85f / peak, 16.f});
                if (scale > 1.05f || scale < 0.95f) {
                    for (std::size_t i = 0; i < clip_length; ++i) {
                        audio_[clip_begin + i] *= scale;
                    }
                }
            }
        }
    }
    const double clip_s = static_cast<double>(clip_samples) / kSampleRate;

    whisper_full_params p =
        whisper_full_default_params(WHISPER_SAMPLING_GREEDY);
    p.n_threads = playing ? std::min(2, config_.num_threads) : config_.num_threads;
    if (cancelled) {
        if (*cancelled) return false;
        p.abort_callback_user_data = cancelled;
        p.abort_callback = [](void* ptr) {
            return static_cast<std::atomic<bool>*>(ptr)->load(std::memory_order_relaxed);
        };
    }
    p.language         = "en";
    p.translate        = false;
    // Keep timestamps to prevent greedy loops, but do not decode a short
    // command again after an early end timestamp (both Wyoming and local).
    p.single_segment   = clip_s <= 5.0;
    bool loop_stopped = false;
    if (p.single_segment && clip_s <= 3.0) {
        p.logits_filter_callback = StopSentenceLoop;
        p.logits_filter_callback_user_data = &loop_stopped;
    }
    p.no_context       = true;
    p.print_progress   = false;
    p.print_realtime   = false;
    p.print_special    = false;
    p.print_timestamps = false;
    p.suppress_blank   = true;
    p.suppress_nst     = true;
    p.max_tokens       = std::clamp(static_cast<int>(clip_s * 6.0) + 8, 16, 64);
    p.temperature_inc  = 0.0f;   // Disable automatic temperature sweeps.
    // Encoder window sized to the clip (50 frames/s); the full 30 s window
    // takes ~8 s on the A113X. Keep a 224-frame floor so short commands
    // retain enough trailing context to avoid misrecognitions and loops.
    const int context_margin = p.single_segment ? 48 : 64;
    p.audio_ctx = std::min(kMaxAudioCtx,
                           std::max(kMinAudioCtx, static_cast<int>(clip_s * 50.0) + context_margin));

    const auto t0 = std::chrono::steady_clock::now();
    state_ = whisper_init_state(ctx_);
    if (state_ == nullptr) {
        LVA_LOGE(kTag, "failed to allocate decoder state");
        text_.clear();
        return false;
    }
    const double init_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - t0).count();

    const int rc = whisper_full_with_state(ctx_, state_, p, audio_.data() + clip_begin,
                                           static_cast<int>(clip_samples));
    std::string text;
    bool at_limit = false;
    // A tonal echo can produce a confident sequence of tokens even when
    // Whisper's initial prediction strongly favors silence. Only veto a
    // single short Assist segment while the device is actually playing.
    const bool playback_noise = rc == 0 && playing && p.single_segment &&
        whisper_full_n_segments_from_state(state_) == 1 &&
        whisper_full_get_segment_no_speech_prob_from_state(state_, 0) > 0.8f;
    if (rc == 0 && !playback_noise) {
        // At most one deterministic retry per Assist request. Keep
        // the speech and 120 ms of its lead-in. Reuse the decoder state.
        constexpr int kShift = kSampleRate * 80 / 1000;
        const bool can_retry = external && cancelled && !playing && allow_retry;
        const bool score = can_retry && clip_s <= 3.0 &&
                           clip_length >= kSampleRate + kShift;
        // A short boundary retry for a loop removes only synthetic zeros.
        constexpr int kPaddingShift = 4 * kFrame;
        const bool padded = padded_lead >= kPaddingShift;
        const bool delayed = can_retry && padded && clip_s > 3.0 && clip_s <= 5.0 &&
                             pcm.size() > 3 * kSampleRate && raw.size() == pcm.size();
        auto best = ReadHypothesis(ctx_, state_, score || delayed, padded, p.max_tokens);
        // A matched, short command already active at the start of the
        // upload can overlap the wake cue. Try the paired channel instead
        // of a second padding shift. Keep the original for repeated loops.
        const bool paired = score && pcm.size() <= 3 * kSampleRate && !raw.empty() &&
                            padded && !best.repeated &&
                            activity.end >= 60 * kFrame && activity.end <= 135 * kFrame &&
                            best.tokens >= 3;
        const bool joined = paired && best.tokens <= 12 && best.min_probability < 0.3f &&
                            best.logprob < -0.8f;
        // A wake tail can dominate a brief command and even exhaust the
        // token budget. Require a matched pair through the entire marker.
        const bool saturated = best.tokens >= p.max_tokens;
        const bool wake_tail = paired && raw.size() >= 40 * kFrame && activity.start < 10 * kFrame &&
                               (joined || (saturated && best.min_probability < 0.15f));
        // Keep the original three-second retry budget for repeated
        // sentences even when the tail detector shortened the clip.
        // Shifting synthetic silence would run a second decode for a
        // loop that CollapseRepeats already handles below.
        const bool long_loop = best.repeated && audio_.size() - clip_begin > 3 * kSampleRate;
        const bool uncertain = delayed && !best.repeated && best.tokens >= 3 && best.tokens <= 12 &&
                               best.min_probability < 0.2f && best.logprob < -0.8f;
        const bool boundary_retry = joined || wake_tail || best.Uncertain();
        const bool loop_retry = score && !boundary_retry && !loop_stopped &&
            NeedsLoopRetry(best, pcm, activity.end - activity.start);
        const bool short_retry = score && !long_loop && (boundary_retry || loop_retry);
        const bool retry_speech = (short_retry || uncertain) && !cancelled->load() &&
                                  !IsNonSpeech(Trim(best.text));
        std::vector<float> alternate;
        if (retry_speech && uncertain) alternate = external_speech::DelayedRetry(raw);
        const bool blank = can_retry && padded && clip_s <= 4.0 && Trim(best.text).empty();
        if (blank && !cancelled->load()) alternate = external_speech::QuietTailRetry(pcm);
        if ((retry_speech && short_retry) || !alternate.empty()) {
            auto retry = p;
            bool retry_stopped = false;
            retry.logits_filter_callback_user_data = &retry_stopped;
            const int shift = loop_retry ? 0 : (best.repeated ? kPaddingShift : kShift);
            int samples = static_cast<int>(clip_samples) - shift;
            const float* input = audio_.data() + clip_begin + shift;
            if (wake_tail) alternate = external_speech::JoinedRetry(pcm);
            const bool tapered = wake_tail && !alternate.empty();
            if (!tapered && joined) alternate = external_speech::RetryInput(raw, activity.end);
            if (!alternate.empty()) {
                input = alternate.data();
                samples = static_cast<int>(alternate.size());
            }
            retry.audio_ctx = std::min(
                kMaxAudioCtx, std::max(kMinAudioCtx, samples * 50 / kSampleRate + context_margin));
            // Keep the same samples. Two extra seconds of encoder context
            // on a <=3 s clip still fit well inside kMaxAudioCtx.
            if (loop_retry) retry.audio_ctx = std::min(kMaxAudioCtx, retry.audio_ctx + 100);
            retry.max_tokens = std::clamp(samples * 6 / kSampleRate + 8, 16, 64);
            LVA_LOGD(kTag, "command retry: %s, %d samples",
                     loop_retry ? "repeated tail" : blank ? "quiet tail" : tapered ? "wake tail" :
                     (alternate.empty() ? "boundary" : "paired"), samples);
            const int status = whisper_full_with_state(ctx_, state_, retry, input, samples);
            if (status == 0) {
                auto next = ReadHypothesis(ctx_, state_, true, padded, retry.max_tokens);
                const float margin = best.repeated ? 0.12f : 0.25f;
                const bool improved = alternate.empty() ? next.logprob > best.logprob + margin
                    : next.logprob > best.logprob && next.min_probability >= 0.2f;
                // Prefer a stronger weakest token when the mean scores
                // are close. A truncated loop inflates its mean score.
                const bool clearer = tapered && !next.repeated &&
                    next.min_probability > best.min_probability &&
                    next.min_probability >= 0.15f &&
                    (next.logprob > best.logprob - 0.10f ||
                     (saturated && next.tokens * 2 < best.tokens &&
                      next.logprob > best.logprob - 0.25f));
                // A blank first pass has no token probabilities to compare.
                // Require a complete, non-looping phrase and a good mean score.
                bool accept = blank
                    ? !next.repeated && next.tokens >= 3 && next.tokens <= 12 && next.logprob > -1.f
                    : (improved || clearer) && (!delayed || !next.repeated) && next.tokens <= best.tokens + 2;
                if (loop_retry) {
                    accept = !next.at_limit && !retry_stopped && !next.repeated &&
                             next.tokens + 2 < best.tokens && next.logprob > -1.2f &&
                             next.text.find_first_of("0123456789") == std::string::npos &&
                             !whisper_text::RepeatedTail(next.text);
                }
                if (accept && next.tokens >= 2 && !IsNonSpeech(Trim(next.text))) {
                    best = std::move(next);
                    loop_stopped = retry_stopped;
                }
            }
        }
        at_limit = best.at_limit;
        text = std::move(best.text);
    }
    whisper_free_state(state_);
    state_ = nullptr;
    audio_.clear();
    audio_.shrink_to_fit();
    malloc_trim(0);

    const double ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - t0).count();
    if (rc != 0) {
        LVA_LOGE(kTag, "whisper_full failed (%d)", rc);
        text_.clear();
        return false;
    }
    const bool short_reply = !guard_wake_chime_ && activity.end - activity.start <= kSampleRate;
    const bool single_burst = p.single_segment && (at_limit || loop_stopped) &&
                              activity.end - activity.start <= 160 * kFrame &&
                              external_speech::SingleBurst(pcm);
    text = whisper_text::CollapseRepeats(Trim(text), {
        .single_segment = p.single_segment,
        .at_limit = at_limit,
        .short_reply = short_reply || single_burst,
        .single_burst = single_burst,
        .loop_stopped = loop_stopped,
    });
    if (IsNonSpeech(text)) text.clear();
    text_ = std::move(text);

    LVA_LOGI(kTag, "decoded %.1f s (audio_ctx=%d) in %.0f ms "
                   "(state init %.0f ms)", clip_s, p.audio_ctx, ms, init_ms);
    return true;
}

}  // namespace lva::audio
