#include "audio/WhisperStt.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <string_view>

#include <malloc.h>

#include "util/Log.h"
#include "whisper.h"

namespace lva::audio {

namespace {

constexpr const char* kTag = "WhisperStt";
constexpr int kSampleRate  = 16000;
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

// Greedy decoding can repeat a whole phrase until it hits the token limit.
std::string CollapseRepeats(const std::string& text, bool short_reply) {
    constexpr std::string_view kDelimiters = " \t\r\n.,?!";
    auto normalized = text;
    for (char& c : normalized) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    const std::string_view view(normalized);
    std::vector<std::string_view> words;
    for (auto begin = view.find_first_not_of(kDelimiters);
         begin != std::string_view::npos;) {
        const auto end = view.find_first_of(kDelimiters, begin);
        words.push_back(view.substr(begin, end - begin));
        begin = view.find_first_not_of(kDelimiters, end);
    }
    // A short follow-up can decode as "No... No.". Keep intentional word
    // repetitions in commands, names and numbers outside this narrow case.
    if (short_reply && words.size() > 1 && (words.front() == "yes" || words.front() == "no") &&
        std::all_of(words.begin() + 1, words.end(), [&](auto word) { return word == words.front(); })) {
        return text.substr(words.front().data() - view.data(), words.front().size());
    }
    for (std::size_t phrase = 2; phrase <= words.size() / 2; ++phrase) {
        const auto last = words[phrase - 1];
        const auto end = static_cast<std::size_t>(last.data() - view.data()) + last.size();
        const bool sentence = text[end] == '.' || text[end] == '?' || text[end] == '!';
        if (words.size() < phrase * 3 &&
            (!sentence || words.size() != phrase * 2)) continue;

        std::size_t i = phrase;
        while (i < words.size() && words[i] == words[i % phrase]) ++i;
        if (i == words.size()) return text.substr(0, end + (sentence ? 1 : 0));
    }
    return text;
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

void WhisperStt::Transcribe() {
    final_ = true;

    // Decode cost scales with clip length, so trim the silence around speech.
    const auto pre  = static_cast<std::size_t>(config_.pre_roll_ms) *
                      kSampleRate / 1000;
    const auto post = static_cast<std::size_t>(kSampleRate / 5);
    const auto& activity = SelectActivity();
    const std::size_t begin = activity.start > pre ? activity.start - pre : 0;
    const std::size_t end = std::min(audio_.size(), activity.end + post);
    if (end <= begin) {
        text_.clear();
        return;
    }
    constexpr std::size_t kMaxClip =
        static_cast<std::size_t>(kMaxAudioCtx - 64) * kSampleRate / 50;
    const std::size_t clip_begin = (end - begin > kMaxClip) ? end - kMaxClip : begin;
    std::size_t clip_length = end - clip_begin;
    // Immediate short replies can begin at sample zero. Give the decoder
    // leading silence for the onset, using the same one-second minimum input.
    constexpr std::size_t kShortReplyLead = kSampleRate / 5;
    if (!guard_wake_chime_ && clip_begin == 0 && activity.start < kShortReplyLead &&
        clip_length + kShortReplyLead <= kSampleRate) {
        const auto lead = kShortReplyLead - activity.start;
        audio_.insert(audio_.begin(), lead, 0.f);
        clip_length += lead;
    }
    const auto clip_samples = std::max(clip_length, static_cast<std::size_t>(kSampleRate));
    if (clip_samples > clip_length) {
        audio_.resize(clip_begin + clip_length);
        audio_.resize(clip_begin + clip_samples, 0.f);
    }
    const double clip_s = static_cast<double>(clip_samples) / kSampleRate;

    whisper_full_params p =
        whisper_full_default_params(WHISPER_SAMPLING_GREEDY);
    p.n_threads        = config_.num_threads;
    p.language         = "en";
    p.translate        = false;
    // Keep timestamps on: without them greedy decoding loops until
    // max_tokens.
    p.no_context       = true;
    p.print_progress   = false;
    p.print_realtime   = false;
    p.print_special    = false;
    p.print_timestamps = false;
    p.suppress_blank   = true;
    p.suppress_nst     = true;
    p.max_tokens       = std::clamp(static_cast<int>(clip_s * 6.0) + 8, 16, 64);
    p.temperature_inc  = 0.0f;   // a fallback re-decode costs ~1 s
    // Encoder window sized to the clip (50 frames/s); the full 30 s window
    // takes ~8 s on the A113X.
    p.audio_ctx = std::min(kMaxAudioCtx, static_cast<int>(clip_s * 50.0) + 64);

    const auto t0 = std::chrono::steady_clock::now();
    state_ = whisper_init_state(ctx_);
    if (state_ == nullptr) {
        LVA_LOGE(kTag, "failed to allocate decoder state");
        text_.clear();
        return;
    }
    const double init_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - t0).count();

    const int rc = whisper_full_with_state(ctx_, state_, p, audio_.data() + clip_begin,
                                           static_cast<int>(clip_samples));
    std::string text;
    if (rc == 0) {
        const int n = whisper_full_n_segments_from_state(state_);
        for (int i = 0; i < n; ++i) {
            text += whisper_full_get_segment_text_from_state(state_, i);
        }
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
        return;
    }
    const bool short_reply = !guard_wake_chime_ && activity.end - activity.start <= kSampleRate;
    text = CollapseRepeats(Trim(text), short_reply);
    if (IsNonSpeech(text)) text.clear();
    text_ = std::move(text);

    LVA_LOGI(kTag, "decoded %.1f s (audio_ctx=%d) in %.0f ms "
                   "(state init %.0f ms): '%s'",
             clip_s, p.audio_ctx, ms, init_ms, text_.c_str());
}

}  // namespace lva::audio
