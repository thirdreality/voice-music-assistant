#include "satellite/Satellite.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>

#include <malloc.h>
#include <optional>
#include <utility>
#include <vector>

#include "app/Defaults.h"
#include "audio/AudioCapture.h"
#include "audio/ExternalWakeWord.h"
#include "audio/HaAudioGain.h"
#include "audio/IAudioPlayer.h"
#include "audio/MicroWakeWord.h"
#include "audio/OpenWakeWord.h"
#include "audio/PcmRingBuffer.h"
#include "audio/WakePrefix.h"
#include "audio/WakeWordEngine.h"
#include "audio/WakeWordScanner.h"
#include "protocol/MessageRegistry.h"
#include "satellite/ConversationReply.h"
#include "satellite/LocalStt.h"
#include "satellite/LocalTts.h"
#include "state/ServerState.h"
#include "tr/LedRing.h"
#include "util/Log.h"

#include "api.pb.h"

namespace lva::satellite {

namespace {

constexpr const char* kTag = "satellite";

constexpr std::size_t kAudioPumpSamples = 1024;
constexpr std::size_t kSamplesPerMs = 16;
constexpr int kWakeHistoryMs = 2000;
// Core's assist_pipeline.const.WAKE_WORD_COOLDOWN is per phrase.
constexpr auto kHaWakeCooldown = std::chrono::seconds(2);
static_assert(std::chrono::milliseconds(kWakeHistoryMs) >= kHaWakeCooldown);
constexpr int kWakeCheckPreRollMs = 1500;
constexpr auto kWakeCheckTimeout = std::chrono::seconds(4);

// Only shorten a trailing wake syllable that has already faded before
// detection. Never wait for later audio or move the detector's timestamp.
int CommandPreRollMs(const audio::PcmRingBuffer& ring) {
    constexpr int full = app::kDefaultWakePreRollMs;
    constexpr int block_ms = 20;
    constexpr int frames = block_ms * kSamplesPerMs;
    constexpr int blocks = full / block_ms;
    constexpr int pause = 100 / block_ms;
    std::array<std::int16_t, frames * 2> pcm;
    std::array<float, blocks> power;
    const auto channels = ring.ChannelCount();
    const auto stride = frames * channels;
    for (int i = 0; i < blocks; ++i) {
        if (ring.Peek(pcm.data(), stride, i * stride) != stride) return full;
        float sum = 0;
        for (std::size_t j = 0; j < stride; j += channels) {
            const float x = pcm[j];
            sum += x * x;
        }
        power[i] = sum / frames;
    }

    // Require a strong onset at the left edge and at least 20 dB of
    // decay. A separate onset, even before detection, may be a command.
    const float peak = *std::max_element(power.begin(), power.end());
    const float quiet = std::min(96.f * 96.f, peak * 0.01f);
    if (peak < 320.f * 320.f || power[0] < peak * 0.04f) return full;
    int last = 0;
    for (int i = 1; i < blocks; ++i) {
        if (power[i] <= quiet) continue;
        if (i - last > 2 || (i >= blocks / 2 && power[i] >= peak * 0.25f)) return full;
        last = i;
    }
    const int gap = blocks - last - 1;
    if (last < 3 || gap < pause) return full;
    // Start inside the quiet interval. Leave at least 60 ms before
    // detection plus every sample already queued after the marker.
    return (gap - 2) * block_ms;
}

// Ducking gain applied to music playback while voice/TTS/announcements are
// active (0.10 = -20 dB so spoken responses remain clearly intelligible).
constexpr double kDuckFactor = 0.10;

constexpr int kMaxPumpsPerTick = 4;

constexpr int kEvtError          = 0;
constexpr int kEvtRunStart       = 1;
constexpr int kEvtRunEnd         = 2;
constexpr int kEvtSttEnd         = 4;
constexpr int kEvtIntentStart    = 5;
constexpr int kEvtIntentEnd      = 6;
constexpr int kEvtSttVadStart    = 11;
constexpr int kEvtSttVadEnd      = 12;
constexpr int kEvtIntentProgress = 100;
constexpr int kEvtTtsEnd         = 8;

constexpr const char* kDuplicateWakeUpCode = "duplicate_wake_up_detected";

constexpr const char* kThinkingSoundPath =
    "/usr/share/thirdreality/sounds/processing.wav";

constexpr const char* kWakeupSoundPath =
    "/usr/share/thirdreality/sounds/wake_word_triggered.flac";

constexpr const char* kTimerFinishedSoundPath =
    "/usr/share/thirdreality/sounds/timer_finished.flac";

constexpr int kTimerMaxRingSeconds = 900;

// LLM conversation agents can take several seconds.
constexpr auto kIntentTimeout = std::chrono::seconds(15);
constexpr auto kLocalTtsStallTimeout = std::chrono::seconds(60);

// HA sends RUN_START right after VoiceAssistantRequest(start=true). If it
// does not, the run was never created and the mic would stream forever.
constexpr auto kHaStartTimeout = std::chrono::seconds(8);
// Longest gap between HA voice events (e.g. a slow LLM intent).
constexpr auto kHaEventTimeout = std::chrono::seconds(60);
constexpr auto kHaSpeechStartTimeout = std::chrono::seconds(60);
// HA can still display listening while waiting for transcription after VAD.
constexpr auto kHaTranscriptionTimeout = std::chrono::seconds(60);
// While HA reports speech, watch audio delivery instead of utterance length.
constexpr auto kHaAudioStallTimeout = std::chrono::seconds(8);

constexpr const char* kLocalSttUnavailable =
    "Local speech recognition is still loading.";
constexpr const char* kLocalNoConnection =
    "I am not connected to Home Assistant.";
constexpr const char* kLocalIntentFailed =
    "Sorry, something went wrong.";


}  // namespace

Satellite::Satellite(lva::state::ServerState& state,
                     lva::audio::PcmRingBuffer& mic_ring,
                     lva::audio::WakeWordEngine& engine,
                     lva::audio::IAudioPlayer* announce_player,
                     lva::audio::IAudioPlayer& music_player,
                     std::function<void(double)> duck_sendspin,
                     std::function<bool()> sendspin_playing)
    : music_player_(&music_player), duck_sendspin_(std::move(duck_sendspin)),
      sendspin_playing_(std::move(sendspin_playing)), state_(state), mic_ring_(mic_ring), engine_(engine),
      announce_player_(announce_player) {}

Satellite::~Satellite() {
    CancelLocalTts();
    wake_configuration_cancel_.store(true, std::memory_order_release);
    if (wake_configuration_.valid()) wake_configuration_.wait();
}

bool Satellite::IsIdle() const {
    return !declining_question_ && !pipeline_active_.load(std::memory_order_acquire) &&
           !speech_active_.load(std::memory_order_acquire) &&
           !timer_ringing_ && local_phase_ == LocalPhase::kIdle &&
           (!local_.tts || !local_.tts->Busy());
}

void Satellite::OnWakeDetected(const std::string& model_id, float prob,
                               std::optional<std::size_t> capture_end, bool requires_verification) {
    if (state_.mic_muted.load(std::memory_order_relaxed)) return;
    const auto detected_at = std::chrono::steady_clock::now();
    const auto capture_position = capture_end ? *capture_end : mic_ring_.WritePosition();
    const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    if (now_ns < refractory_until_ns_.load(std::memory_order_relaxed)) {
        return;  // fast-path drop on ww-engine thread
    }
    std::lock_guard<std::mutex> lock(pending_wake_mutex_);
    if (state_.mic_muted.load(std::memory_order_relaxed) || pending_wake_) return;
    pending_wake_ = PendingWake{model_id, prob, capture_position, capture_end.has_value(),
                                requires_verification, detected_at};
}

void Satellite::OnStopDetected() {
    if (state_.mic_muted.load(std::memory_order_relaxed)) return;
    // Wake-word thread: only post the event; OnLoopTick handles it.
    pending_stop_.store(true, std::memory_order_release);
}

void Satellite::ProcessStopDetected() {
    if (state_.mic_muted.load(std::memory_order_relaxed)) return;
    if (!pipeline_active_ && !timer_ringing_) return;

    // Ignore stop words during the wake chime, except to stop a timer.
    if (!timer_ringing_) {
        const auto now_ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now()
                    .time_since_epoch()).count();

        const auto guard_until_ns =
            stop_guard_until_ns_.load(
                std::memory_order_relaxed);

        if (guard_until_ns != 0 &&
            now_ns < guard_until_ns) {
            const auto remaining_ms =
                (guard_until_ns - now_ns) / 1'000'000LL;

            LVA_LOGD(
                kTag,
                "stop-word guard suppressed detection "
                "(remaining_ms=%lld)",
                static_cast<long long>(remaining_ms));
            return;
        }
    }

    if (timer_ringing_) {
        LVA_LOGI(kTag, "stop word → stopping timer ring");
        StopTimerRing();
    } else if (announce_player_) {
        LVA_LOGI(kTag, "stop word → stopping TTS");
        continue_conversation_ = false;
        continue_listen_at_ns_.store(0, std::memory_order_relaxed);
        StopForeground();
        if (speech_active_) {
            FinishSpeech(false);
        } else {
            wake_sound_pending_ = false;
            CancelLocalTurn();
            if (!UseLocalInput()) {
                ResetHaPipeline("stop word during voice input");
            } else {
                DisarmHaWatchdog();
                pipeline_active_ = false;
                Unduck();
                lva::tr::Show(lva::tr::LedState::Idle);
            }
        }
    }
}

void Satellite::OnTapPressed() {
    tap_started_during_speech_.store(speech_active_,
                                     std::memory_order_release);
    tap_down_pending_.store(true, std::memory_order_release);
}

bool Satellite::AbortSpeechIfSpeaking() {
    const bool tap_down_seen =
        tap_down_pending_.exchange(false, std::memory_order_acq_rel);
    const bool started_during_speech = tap_down_seen
        ? tap_started_during_speech_.exchange(false,
                                               std::memory_order_acq_rel)
        : speech_active_.load(std::memory_order_acquire);
    if (!started_during_speech) {
        return false;
    }
    if (!speech_active_) {
        continue_conversation_ = false;
        continue_listen_at_ns_.store(0, std::memory_order_relaxed);
        CancelLocalTurn();
        if (is_streaming_audio_) {
            StopAudioStreaming();
            if (state_.broadcast) {
                ::VoiceAssistantRequest req;
                req.set_start(false);
                state_.broadcast(lva::proto::kIdVoiceAssistantRequest, req);
            }
        }
        pipeline_active_ = false;
        Unduck();
        lva::tr::Show(lva::tr::LedState::Idle);
        return true;
    }
    if (announce_player_ == nullptr) return true;

    LVA_LOGI(kTag, "tap during speech → stopping speech");
    continue_conversation_ = false;
    continue_listen_at_ns_.store(0, std::memory_order_relaxed);
    StopForeground();
    FinishSpeech(false);
    return true;
}

bool Satellite::PlayForeground(const std::string& media, std::function<void(bool)> done) {
    const auto playback = ++foreground_playback_;
    if (!done) return announce_player_->Play(media);
    return announce_player_->Play(media, [this, playback, done = std::move(done)](bool ok) {
        if (playback != foreground_playback_) return;
        ++foreground_playback_;
        done(ok);
    });
}

void Satellite::StopForeground() {
    ++foreground_playback_;
    announce_player_->Stop();
}

void Satellite::PrepareForMediaAnnouncement() {
    if (timer_ringing_) StopTimerRing();
    const bool waking = wake_sound_pending_.exchange(false, std::memory_order_acq_rel);
    if (waking && announce_player_) StopForeground();
    if (is_streaming_audio_ || ha_run_started_) {
        // RUN_START..RUN_END includes the wait for transcription/intent after
        // VAD_END, even though the microphone stream is already closed.
        DiscardHaEventsForAnnouncement();
        ResetHaPipeline("announcement replacing HA run");
    } else if (waking || local_phase_ != LocalPhase::kIdle || continue_listen_at_ns_ != 0) {
        CancelLocalTurn();
        continue_conversation_ = false;
        FinishLocalTurn();
    }
    if (!speech_active_ || announce_player_ == nullptr) return;

    LVA_LOGI(kTag, "media announcement replacing speech");
    continue_conversation_ = false;
    continue_listen_at_ns_.store(0, std::memory_order_relaxed);
    StopForeground();
    FinishSpeech(false);
}

bool Satellite::OwnsAnnouncePlayback() const {
    return pipeline_active_.load(std::memory_order_acquire) || timer_ringing_;
}

std::string Satellite::WakeWordPhraseFor(const std::string& model_id) const {
    if (const auto it = external_wake_words_.find(model_id);
        it != external_wake_words_.end() && !it->second.wake_word.empty()) {
        return it->second.wake_word;
    }
    for (const auto& m : engine_.SnapshotModels()) {
        if (m != nullptr && m->config().id == model_id &&
            !m->config().wake_word.empty()) {
            return m->config().wake_word;
        }
    }
    for (const auto& m : engine_.SnapshotOpenModels()) {
        if (m != nullptr && m->config().id == model_id &&
            !m->config().wake_word.empty()) {
            return m->config().wake_word;
        }
    }
    LVA_LOGW(kTag, "no phrase for wake model id '%s'; reporting id as phrase",
             model_id.c_str());
    return model_id;
}

void Satellite::StartPipeline(const PendingWake& wake) {
    if (state_.mic_muted.load(std::memory_order_relaxed)) return;
    const auto now = std::chrono::steady_clock::now();
    const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        now.time_since_epoch()).count();
    const bool barge_in = pipeline_active_ && speech_active_ &&
                          announce_player_ != nullptr;
    if (!barge_in &&
        now_ns < refractory_until_ns_.load(std::memory_order_relaxed)) {
        const auto remaining_ms =
            (refractory_until_ns_.load(std::memory_order_relaxed) - now_ns)
            / 1'000'000;
        LVA_LOGD(kTag, "wake suppressed (refractory %lld ms remaining)",
                 static_cast<long long>(remaining_ms));
        return;
    }
    // Verification applies to a fresh HA turn. Barge-in, timers and local
    // speech use the ordinary wake path.
    const bool local_voice = LocalVoiceEnabled();
    if (!local_voice && state_.RequestedVoiceBackend() != "ha") return;
    const bool check_requested = !wake.model_id.empty() && VerificationRequested();
    // Player state detects playback even when the AFE has no render reference.
    const bool playback_at_wake = barge_in || timer_ringing_ || PlaybackActive();
    const bool bypass_check = check_requested && playback_at_wake;
    const bool verify = check_requested && !bypass_check && wake.aligned_capture_position;
    // Never turn a verification-only hit into a barge-in or an ordinary turn.
    if (wake.requires_verification && !verify) return;
    if (pipeline_active_) {
        if (barge_in) {
            LVA_LOGI(kTag,
                     "wake during speech -> stopping speech and restarting");
            continue_conversation_ = false;
            continue_listen_at_ns_.store(0, std::memory_order_relaxed);
            StopForeground();
            FinishSpeech(false);
        } else {
            LVA_LOGD(kTag, "wake during active pipeline; ignoring");
            return;
        }
    }
    if (declining_question_) {
        // Core will finish the preempted question shortly. Keep a concurrent
        // fresh wake so its new run cannot be mistaken for the refused run.
        std::lock_guard<std::mutex> lock(pending_wake_mutex_);
        if (!pending_wake_) pending_wake_ = wake;
        return;
    }
    if (timer_ringing_) {
        // Silencing the timer and opening the turn are one user action: the
        // wake word that stops the ring is the same one that starts listening.
        // Stopping the ring and returning would make the user say the wake
        // word twice.
        LVA_LOGI(kTag, "wake during timer ring — stopping ring and listening");
        StopTimerRing();
    }
    std::uint32_t wake_audio_bytes = 0;
    if (!local_voice) {
        const auto channels = mic_ring_.ChannelCount();
        // The verified prefix describes the actual detector boundary. Never
        // shorten it to compensate for a server-side STT trim.
        int pre_roll_ms = verify ? kWakeCheckPreRollMs
                                 : std::clamp(state_.wake_pre_roll_ms, 0, kWakeHistoryMs);
        auto retained = mic_ring_.KeepFrom(
            wake.capture_position, pre_roll_ms * kSamplesPerMs * channels);
        if (!verify && !playback_at_wake && wake.aligned_capture_position &&
            !wake.model_id.empty() && pre_roll_ms == app::kDefaultWakePreRollMs &&
            retained.pre_roll_samples == pre_roll_ms * kSamplesPerMs * channels) {
            const int adjusted = CommandPreRollMs(mic_ring_);
            if (adjusted < pre_roll_ms) {
                pre_roll_ms = adjusted;
                retained = mic_ring_.KeepFrom(wake.capture_position, pre_roll_ms * kSamplesPerMs * channels);
            }
            if (wake_prefix_ && state_.preferences.wake_sound) {
                constexpr auto samples = audio::WakePrefix::kSamples;
                std::array<std::int16_t, samples * 2> head;
                const auto count = samples * channels;
                if (channels && channels <= 2 && mic_ring_.Peek(head.data(), count, 0) == count) {
                    for (std::size_t i = 0; i < samples; ++i) head[i] = head[i * channels];
                    wake_prefix_->Remember({head.data(), samples}, pre_roll_ms);
                }
            }
        }
        if (verify) {
            wake_audio_bytes = static_cast<std::uint32_t>(
                (retained.pre_roll_samples / channels) * sizeof(std::int16_t));
        }
        if (wake.requires_verification && wake_audio_bytes == 0) return;
        const auto frames = retained.samples / channels;
        LVA_LOGD(kTag, "wake audio retained: %zu samples (%.0f ms), pre-roll=%d ms",
                 frames, static_cast<double>(frames) / kSamplesPerMs, pre_roll_ms);
        LVA_LOGD(kTag, "wake PCM: aligned=%d channels=%zu prefix_frames=%zu post_wake_frames=%zu",
                 wake.aligned_capture_position, channels, retained.pre_roll_samples / channels,
                 frames - retained.pre_roll_samples / channels);
    }

    ha_question_answer_ = false;
    const std::string wake_word_phrase = WakeWordPhraseFor(wake.model_id);
    LVA_LOGI(kTag, "starting voice pipeline (wake='%s')",
             wake_word_phrase.c_str());
    // Core defaults to assistant 1 with no phrase. With two wake words it
    // selects by phrase, and the order of the model IDs need not match the
    // assistant slots. Preserve either phrase in that case.
    active_wake_phrase_ = !local_voice && state_.preferences.active_wake_words.size() > 1
        ? wake_word_phrase : std::string{};
    conversation_id_.clear();  // A fresh wake starts a new local conversation.

    refractory_until_ns_.store(now_ns + 2'000'000'000LL,
                               std::memory_order_relaxed);

    constexpr std::int64_t kStopGuardNs =
        1'000'000'000LL;

    stop_guard_until_ns_.store(
        now_ns + kStopGuardNs,
        std::memory_order_relaxed);

    LVA_LOGD(
        kTag,
        "stop-word guard armed: 1000 ms");

    StopAudioStreaming();
    pipeline_active_       = true;
    DisarmHaWatchdog();
    tts_url_.clear();
    tts_played_            = false;
    continue_conversation_ = false;
    speech_active_         = false;

    if (wake_audio_bytes == 0) {
        lva::tr::Show(lva::tr::LedState::Listening);
        Duck();
    }
    if (!local_voice) {
        wake_detected_at_ = wake.detected_at;
        first_audio_pending_ = true;
        if (bypass_check) LVA_LOGD(kTag, "HA wake verification bypassed during speaker playback");
        OpenStreamToHa(wake_word_phrase, wake, wake_audio_bytes, playback_at_wake);
        if (is_streaming_audio_) PumpAudioToHa();
    }
    if (wake_audio_bytes != 0 || (bypass_check && is_streaming_audio_)) return;

    if (!state_.preferences.wake_sound || announce_player_ == nullptr) {
        if (local_voice) BeginLocalListening();
        return;
    }
    if (local_voice && local_.stt->Ready()) {
        local_.stt->PrepareUtterance();
    }

    // Play the wake chime even if HA is unavailable and the turn was reset.
    wake_sound_pending_ = pipeline_active_.load(std::memory_order_relaxed);
    const bool started = PlayForeground(kWakeupSoundPath, [this, local_voice](bool ok) {
        if (!wake_sound_pending_.exchange(false, std::memory_order_acq_rel)) return;
        if (!ok) LVA_LOGW(kTag, "wake sound failed; continuing voice without chime");
        // Audio recorded while this submitted chime was playing still belongs
        // to the user, including when the decoder reports a late failure.
        if (local_voice && pipeline_active_) BeginLocalListening(true, ok);
    });
    if (!started) {
        LVA_LOGW(kTag, "wake sound failed; continuing voice without chime");
        wake_sound_pending_ = false;
        if (local_voice && pipeline_active_) BeginLocalListening();
    }
}

void Satellite::OpenStreamToHa(const std::string& wake_word_phrase, const PendingWake& wake,
                               std::uint32_t wake_audio_bytes, bool playback_at_wake) {
    if (!pipeline_active_) return;

    if (!state_.broadcast || !state_.has_voice_client ||
        !state_.has_voice_client()) {
        LVA_LOGW(kTag, "no connected HA client; cannot start voice pipeline");
        ResetHaPipeline("no connected HA client");
        return;
    }
    ::VoiceAssistantRequest req;
    req.set_start(true);
    req.set_wake_word_phrase(wake_word_phrase);
    if (wake_audio_bytes != 0) {
        req.set_wake_word_id(wake.model_id);
        req.set_wake_word_audio_bytes(wake_audio_bytes);
        if (mic_ring_.ChannelCount() == 2) req.set_wake_word_audio_bytes2(wake_audio_bytes);
        req.set_wake_word_probability(wake.prob);
    }
    const float gain = lva::audio::HaAudioGain(
        state_.ha_audio_gain, mic_ring_, playback_at_wake, state_.preferences.speech_boost_db);
    req.mutable_audio_settings()->set_volume_multiplier(gain);
    if (!state_.broadcast(lva::proto::kIdVoiceAssistantRequest, req)) {
        LVA_LOGW(kTag, "HA voice pipeline request was not delivered");
        ResetHaPipeline("HA voice request not delivered");
        return;
    }
    is_streaming_audio_ = true;
    if (wake_audio_bytes != 0) {
        wake_audio_subscription_revision_ = state_.voice_subscription_revision;
        wake_verification_deadline_ = std::chrono::steady_clock::now() + kWakeCheckTimeout;
        LVA_LOGD(kTag, "HA wake audio prefix: %u bytes per channel for %s",
                 wake_audio_bytes, wake.model_id.c_str());
    }
    LVA_LOGD(kTag, "HA start requested %.1f ms after wake detection",
             std::chrono::duration<double, std::milli>(
                 std::chrono::steady_clock::now() - wake_detected_at_).count());
    state_.voice_diagnostics.ClearTurn();
    state_.voice_diagnostics.gain = gain;
    ArmHaWatchdog(kHaStartTimeout);
    ha_run_started_ = false;
    ha_user_speaking_ = false;
    ha_vad_end_at_ = {};
    ha_stt_end_at_ = {};
    ha_audio_delivered_ = false;
    ha_last_audio_at_ = std::chrono::steady_clock::now();
    ha_wait_deadline_ = ha_last_audio_at_ + kHaSpeechStartTimeout;
}

void Satellite::EndCheckedWake(const char* reason, bool accepted, bool notify_ha) {
    wake_verification_deadline_ = {};
    if (!pipeline_active_) return;
    if (accepted) {
        LVA_LOGD(kTag, "wake word accepted by HA");
        lva::tr::Show(lva::tr::LedState::Listening);
        Duck();
        return;
    }
    mic_ring_.KeepLatest(0);
    ResetHaPipeline(reason, notify_ha);
}

void Satellite::PumpAudioToHa() {
    if (state_.RequestedVoiceBackend() != "ha") {
        if (is_streaming_audio_) CancelMicrophoneInput();
        mic_ring_.KeepLatest(0);
        return;
    }
    if (wake_audio_subscription_revision_ &&
        *wake_audio_subscription_revision_ != state_.voice_subscription_revision) {
        ResetHaPipeline("HA wake audio subscription changed");
        return;
    }
    // The consumer advances the read cursor to maintain rolling history;
    // capture never rewrites unread samples or moves the consumer's cursor.
    if (state_.mic_muted.load(std::memory_order_relaxed) || !state_.broadcast ||
        !state_.has_voice_client || !state_.has_voice_client() || UseLocalInput() || declining_question_) {
        mic_ring_.KeepLatest(0);
        return;
    }
    const auto channels = mic_ring_.ChannelCount();
    if (!is_streaming_audio_) {
        mic_ring_.KeepLatest(kWakeHistoryMs * kSamplesPerMs * channels);
        return;
    }

    std::array<std::int16_t, kAudioPumpSamples * 2> chunk;
    std::array<std::int16_t, kAudioPumpSamples> speech, raw;
    for (int i = 0; i < kMaxPumpsPerTick; ++i) {
        const std::size_t got = mic_ring_.Read(chunk.data(), kAudioPumpSamples * channels);
        if (got == 0) break;

        ::VoiceAssistantAudio audio_msg;
        if (channels == 2) {
            const auto frames = got / 2;
            for (std::size_t frame = 0; frame < frames; ++frame) {
                speech[frame] = chunk[2 * frame];
                raw[frame] = chunk[2 * frame + 1];
            }
            const auto bytes = frames * sizeof(std::int16_t);
            audio_msg.set_data(reinterpret_cast<const char*>(speech.data()), bytes);
            audio_msg.set_data2(reinterpret_cast<const char*>(raw.data()), bytes);
        } else {
            audio_msg.set_data(reinterpret_cast<const char*>(chunk.data()),
                               got * sizeof(std::int16_t));
        }
        if (state_.broadcast(lva::proto::kIdVoiceAssistantAudio, audio_msg)) {
            if (wake_prefix_ && channels == 2) wake_prefix_->Append({chunk.data(), got});
            auto& metrics = state_.voice_diagnostics;
            // Measure only successfully queued input, before HA's multiplier.
            int enhanced_peak = 0, raw_peak = 0;
            for (std::size_t j = 0; j < got; j += channels) {
                enhanced_peak = std::max(enhanced_peak, std::abs(int(chunk[j])));
                if (channels == 2) raw_peak = std::max(raw_peak, std::abs(int(chunk[j + 1])));
            }
            const auto update_peak = [](std::optional<float>& reading, int peak) {
                reading = std::max(reading.value_or(0.f), 100.f * peak / 32768.f);
            };
            update_peak(metrics.enhanced_peak_pct, enhanced_peak);
            if (channels == 2) update_peak(metrics.raw_peak_pct, raw_peak);
            ha_audio_delivered_ = true;
            ha_last_audio_at_ = std::chrono::steady_clock::now();
            if (first_audio_pending_) {
                first_audio_pending_ = false;
                metrics.first_packet_ms = std::chrono::duration<float, std::milli>(
                    ha_last_audio_at_ - wake_detected_at_).count();
                LVA_LOGD(kTag, "first HA audio sent %.1f ms after wake detection",
                         std::chrono::duration<double, std::milli>(
                             ha_last_audio_at_ - wake_detected_at_).count());
            }
        } else {
            ResetHaPipeline("HA audio delivery failed");
            break;
        }
    }
}

void Satellite::StopAudioStreaming() {
    first_audio_pending_ = false;
    wake_verification_deadline_ = {};
    wake_audio_subscription_revision_.reset();
    if (!is_streaming_audio_) return;
    is_streaming_audio_ = false;
    ha_user_speaking_ = false;
    LVA_LOGD(kTag, "stopped streaming audio to HA");
}

void Satellite::BeginListening() {
    if (ha_question_answer_ && (!state_.AllowsHaQuestionAudio() ||
                                state_.mic_muted.load(std::memory_order_relaxed))) {
        DeclineHaQuestion();
        ResetHaPipeline("HA question input disabled", false);
        return;
    }
    if (state_.mic_muted.load(std::memory_order_relaxed)) {
        OnMicMuted();
        return;
    }
    if (UseLocalInput()) {
        pipeline_active_ = true;
        BeginLocalListening();
        return;
    }
    if (!ha_question_answer_ && state_.RequestedVoiceBackend() != "ha") {
        CancelMicrophoneInput();
        return;
    }
    if (!state_.broadcast || !state_.has_voice_client ||
        !state_.has_voice_client()) {
        LVA_LOGW(kTag, "no connected HA client; cannot continue listening");
        ResetHaPipeline("no connected HA client");
        return;
    }
    // Drop TTS at the normal end of the settle delay. If Core still needs
    // time before it accepts the routing phrase again, keep the user's first
    // words in the capture ring and defer only the request and upload.
    if (!buffering_followup_ || ha_question_answer_) {
        mic_ring_.KeepLatest(0);
        lva::tr::Show(lva::tr::LedState::Listening);
    }
    if (!active_wake_phrase_.empty() &&
        std::chrono::steady_clock::now() < ha_phrase_ready_at_) {
        buffering_followup_ = true;
        continue_listen_at_ns_.store(std::chrono::duration_cast<std::chrono::nanoseconds>(
            ha_phrase_ready_at_.time_since_epoch()).count(), std::memory_order_release);
        return;
    }
    buffering_followup_ = false;
    is_streaming_audio_ = true;
    pipeline_active_    = true;
    ::VoiceAssistantRequest req;
    req.set_start(true);
    const float gain = lva::audio::HaAudioGain(
        state_.ha_audio_gain, mic_ring_, PlaybackActive(), state_.preferences.speech_boost_db);
    req.mutable_audio_settings()->set_volume_multiplier(gain);
    if (!active_wake_phrase_.empty()) {
        req.set_wake_word_phrase(active_wake_phrase_);
    }
    if (!state_.broadcast(lva::proto::kIdVoiceAssistantRequest, req)) {
        LVA_LOGW(kTag, "HA continued-listening request was not delivered");
        ResetHaPipeline("HA continued-listening request not delivered");
        return;
    }
    state_.voice_diagnostics.ClearTurn();
    state_.voice_diagnostics.gain = gain;
    ArmHaWatchdog(kHaStartTimeout);
    ha_run_started_ = false;
    ha_user_speaking_ = false;
    ha_vad_end_at_ = {};
    ha_stt_end_at_ = {};
    ha_audio_delivered_ = false;
    ha_last_audio_at_ = std::chrono::steady_clock::now();
    ha_wait_deadline_ = ha_last_audio_at_ + kHaSpeechStartTimeout;
}

bool Satellite::ScheduleContinuedListening(const char* reason) {
    const bool pipeline = pipeline_active_.load(std::memory_order_relaxed);
    const bool continuing = continue_conversation_.load(std::memory_order_relaxed);
    const bool speech = speech_active_.load(std::memory_order_relaxed);
    if (!pipeline || !continuing || speech ||
        state_.mic_muted.load(std::memory_order_relaxed)) {
        LVA_LOGD(kTag, "%s — not continuing: pipeline=%d continue=%d speech=%d",
                 reason, pipeline ? 1 : 0, continuing ? 1 : 0, speech ? 1 : 0);
        return false;
    }

    // The current turn has finished. The settle timer owns the transition until
    // BeginListening() starts the next run and arms its start watchdog.
    DisarmHaWatchdog();
    const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    std::int64_t expected = 0;
    if (!continue_listen_at_ns_.compare_exchange_strong(
            expected, now_ns + state_.continue_conversation_delay_ns,
            std::memory_order_release, std::memory_order_relaxed)) {
        return true;  // Already scheduled; do not postpone or end the turn.
    }
    buffering_followup_ = false;
    lva::tr::Show(lva::tr::LedState::Thinking);
    LVA_LOGI(kTag, "%s — continuing conversation after %lld ms", reason,
             static_cast<long long>(state_.continue_conversation_delay_ns / 1'000'000));
    return true;
}

void Satellite::PlayTts() {
    if (tts_url_.empty()) {
        LVA_LOGW(kTag, "PlayTts called with empty url");
        return;
    }
    if (tts_played_) {
        LVA_LOGD(kTag, "PlayTts: already played; skip");
        return;
    }
    if (announce_player_ == nullptr) {
        LVA_LOGW(kTag, "PlayTts: no announce player");
        return;
    }

    tts_played_ = true;
    speech_receipt_ = state_.announcement_receipt;
    wake_sound_pending_ = false;  // TTS may replace a still-playing wake chime.
    DisarmHaWatchdog();  // FinishSpeech ends the turn from here
    LVA_LOGI(kTag, "playing TTS: %s", tts_url_.c_str());
    lva::tr::Show(lva::tr::LedState::Speaking);

    if (timer_ringing_) StopTimerRing();
    continue_listen_at_ns_.store(0, std::memory_order_relaxed);
    speech_active_ = true;
    if (!PlayForeground(tts_url_, [this](bool ok) {
        if (!ok) LVA_LOGW(kTag, "TTS playback failed asynchronously");
        FinishSpeech(ok);
    })) {
        LVA_LOGW(kTag, "TTS playback could not start; ending voice turn");
        continue_conversation_ = false;
        continue_listen_at_ns_.store(0, std::memory_order_relaxed);
        FinishSpeech(false);
    }
}

void Satellite::FinishSpeech(bool success) {
    const bool settled = std::exchange(question_answer_at_, {}) != std::chrono::steady_clock::time_point{};
    if (!settled && success && speech_active_ && speech_receipt_ && ha_question_prompt_ &&
        continue_conversation_ && state_.AllowsHaQuestionAudio() && !state_.mic_muted) {
        // Keep the requester in Core's bounded announce wait through the settle
        // delay. The receipt and answer START must go to the same live owner.
        question_answer_at_ = std::chrono::steady_clock::now() +
            std::chrono::nanoseconds(state_.continue_conversation_delay_ns);
        return;
    }
    if (!speech_active_.exchange(false, std::memory_order_acq_rel)) return;
    CancelLocalTts();
    if (!success) {
        continue_conversation_ = false;
        continue_listen_at_ns_.store(0, std::memory_order_relaxed);
    }

    const bool was_local = std::exchange(local_speech_, false);
    auto receipt = std::exchange(speech_receipt_, {});
    if (!was_local && receipt) {
        if (!receipt(success, ha_question_prompt_)) {
            ha_question_prompt_ = false;
            continue_conversation_ = false;
        }
    } else if (state_.broadcast && !was_local) {
        ::VoiceAssistantAnnounceFinished done;
        done.set_success(success);
        state_.broadcast(lva::proto::kIdVoiceAssistantAnnounceFinished, done);
    }
    if (std::exchange(ha_question_prompt_, false)) {
        if (!success || !continue_conversation_ || !state_.AllowsHaQuestionAudio() ||
            state_.mic_muted.load(std::memory_order_relaxed)) {
            continue_conversation_ = false;
            DeclineHaQuestion();
        } else {
            ha_question_answer_ = true;
        }
    }
    if (settled && ha_question_answer_ && continue_conversation_) {
        BeginListening();
        return;
    }
    if (continue_conversation_ && ScheduleContinuedListening("speech done")) return;
    ha_question_answer_ = false;
    conversation_id_.clear();
    DisarmHaWatchdog();
    pipeline_active_ = false;
    continue_conversation_ = false;
    continue_listen_at_ns_.store(0, std::memory_order_relaxed);
    active_wake_phrase_.clear();
    lva::tr::Show(lva::tr::LedState::Idle);
    Unduck();
    ::malloc_trim(0);
}

void Satellite::PlayAnnounce(const std::string& media_id,
                             const std::string& preannounce_media_id,
                             const std::string& text,
                             bool start_conversation) {
    // HA may already have synthesized this announcement with our Wyoming voice.
    const bool synthesize = LocalVoiceEnabled() && local_.tts && !text.empty() &&
                            (!state_.sharing_tts || media_id.empty());
    if (!announce_player_ || (!synthesize && media_id.empty())) {
        if (state_.broadcast) {
            ::VoiceAssistantAnnounceFinished done;
            done.set_success(false);
            state_.broadcast(lva::proto::kIdVoiceAssistantAnnounceFinished, done);
        }
        if (start_conversation) DeclineHaQuestion();
        return;
    }

    PrepareForMediaAnnouncement();
    CancelLocalTurn();
    StopForeground();
    continue_listen_at_ns_.store(0, std::memory_order_relaxed);
    pipeline_active_ = true;
    DisarmHaWatchdog();
    Duck();
    active_wake_phrase_.clear();
    speech_receipt_ = state_.announcement_receipt;
    ha_question_prompt_ = start_conversation;
    ha_question_answer_ = false;
    continue_conversation_ = start_conversation;

    speech_active_ = true;
    local_speech_  = false;
    if (synthesize) {
        const auto generation = local_.tts->Submit(text);
        if (generation != 0) {
            pending_tts_ = PendingTts{generation, media_id, preannounce_media_id,
                std::chrono::steady_clock::now() + kLocalTtsStallTimeout};
            lva::tr::Show(lva::tr::LedState::Thinking);
            return;
        }
        LVA_LOGW(kTag, "local TTS worker unavailable; using announcement media");
    }
    PlayAnnouncementMedia(media_id, preannounce_media_id);
}

void Satellite::PlayAnnouncementMedia(const std::string& media_id,
                                       const std::string& preannounce_media_id) {
    if (media_id.empty() || announce_player_ == nullptr) {
        continue_conversation_ = false;
        FinishSpeech(false);
        return;
    }
    auto play_main = [this, media_id, preannounce_media_id](bool preannounce_ok) {
        if (!speech_active_) return;
        if (!preannounce_ok) {
            LVA_LOGW(kTag, "preannouncement failed: %s; continuing with announcement",
                     preannounce_media_id.c_str());
        }
        lva::tr::Show(lva::tr::LedState::Speaking);
        if (!PlayForeground(media_id, [this](bool ok) {
            if (!ok) LVA_LOGW(kTag, "announcement playback failed asynchronously");
            FinishSpeech(ok);
        })) {
            LVA_LOGW(kTag, "announcement playback failed: %s", media_id.c_str());
            continue_conversation_ = false;
            FinishSpeech(false);
        }
    };

    if (!preannounce_media_id.empty()) {
        if (!PlayForeground(preannounce_media_id,
                                    play_main)) {
            // Keep the local callable for synchronous failure: Play() does
            // not invoke its callback when it returns false.
            play_main(false);
        }
    } else {
        play_main(true);
    }
}

void Satellite::Duck() {
    voice_ducked_ = true;
    UpdateMusicDucking();
}

void Satellite::Unduck() {
    voice_ducked_ = false;
    UpdateMusicDucking();
}

void Satellite::SetForegroundPlaying(bool active) {
    foreground_playing_ = active;
    UpdateMusicDucking();
}

void Satellite::UpdateMusicDucking() {
    double level = 1.0;
    if (voice_ducked_ || timer_ringing_ || foreground_playing_) {
        release_started_ = {};
    } else {
        if (ducking_level_ == 0.0) return;
        const auto now = std::chrono::steady_clock::now();
        if (release_started_ == std::chrono::steady_clock::time_point{}) release_started_ = now;
        // Recover over one second. A new foreground sound interrupts the ramp.
        level = std::max(0.0, 1.0 - std::chrono::duration<double>(now - release_started_).count());
    }
    if (level == ducking_level_) return;
    ducking_level_ = level;
    if (duck_sendspin_) duck_sendspin_(level);
    music_player_->SetGain(1.0 - (1.0 - kDuckFactor) * level);
}

void Satellite::StartTimerRing(const std::string& timer_id) {
    if (timer_ringing_) return;  // already ringing
    if (wake_sound_pending_.exchange(false, std::memory_order_acq_rel) && LocalVoiceEnabled()) {
        // Local listening starts from the chime completion. Replacing the chime
        // also cancels its pending capture and permits an immediate new wake.
        CancelLocalTurn();
        continue_conversation_ = false;
        FinishLocalTurn();
        refractory_until_ns_.store(0, std::memory_order_relaxed);
    }
    if (speech_active_ && announce_player_ != nullptr) {
        continue_conversation_ = false;
        continue_listen_at_ns_.store(0, std::memory_order_relaxed);
        StopForeground();
        FinishSpeech(false);
    }
    ringing_timer_id_ = timer_id;
    timer_ringing_    = true;
    timer_ring_start_ = std::chrono::steady_clock::now();
    LVA_LOGI(kTag, "TIMER_FINISHED — ringing (timer_id=%s)", ringing_timer_id_.c_str());
    if (announce_player_ != nullptr) {
        if (!PlayForeground(kTimerFinishedSoundPath, [this](bool ok) {
            OnTimerSoundEof(ok);
        })) {
            LVA_LOGW(kTag, "timer sound failed; stopping ring");
            StopTimerRing();
            return;
        }
    }
    UpdateMusicDucking();
    lva::tr::ShowTimerRinging(true);
}

void Satellite::StopTimerRing() {
    if (!timer_ringing_) return;
    timer_ringing_ = false;
    ringing_timer_id_.clear();
    if (announce_player_ != nullptr) {
        StopForeground();
    }
    UpdateMusicDucking();
    lva::tr::ShowTimerRinging(false);
}

void Satellite::OnTimerSoundEof(bool success) {
    if (!timer_ringing_) return;  // user cancelled
    if (!success) {
        LVA_LOGW(kTag, "timer sound failed asynchronously; stopping ring");
        StopTimerRing();
        return;
    }

    const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now() - timer_ring_start_).count();
    if (elapsed >= kTimerMaxRingSeconds) {
        LVA_LOGI(kTag, "timer ring auto-stopped after %lld s",
                 static_cast<long long>(elapsed));
        StopTimerRing();
        return;
    }
    if (announce_player_ != nullptr) {
        if (!PlayForeground(kTimerFinishedSoundPath, [this](bool ok) {
            OnTimerSoundEof(ok);
        })) {
            LVA_LOGW(kTag, "timer sound replay failed; stopping ring");
            StopTimerRing();
        }
    }
}

void Satellite::DeclineHaQuestion(bool already_requested) {
    ha_question_answer_ = false;
    if (!state_.broadcast || !state_.has_voice_client || !state_.has_voice_client()) return;
    // Core awaits STT_END or RUN_END even when the announcement receipt reports
    // failure. Abort only once Core has actually started its run: an aborted
    // task that never entered RUN_START does not emit RUN_END.
    declining_question_ = true;
    decline_deadline_ = std::chrono::steady_clock::now() + kHaStartTimeout;
    if (!already_requested || ha_run_started_) {
        ::VoiceAssistantRequest req;
        req.set_start(!already_requested);
        if (req.start()) req.mutable_audio_settings()->set_volume_multiplier(1.0f);
        if (!state_.broadcast(lva::proto::kIdVoiceAssistantRequest, req)) declining_question_ = false;
    }
}

void Satellite::DiscardHaEventsForAnnouncement() {
    if (ha_run_started_) {
        announcement_ha_events_ = AnnouncementHaEvents::kWaitForRunStart;
    } else if (announcement_ha_events_ == AnnouncementHaEvents::kNormal) {
        announcement_ha_events_ = AnnouncementHaEvents::kWaitForRequest;
    }
    ha_run_started_ = false;
}

bool Satellite::IgnoreHaEventAfterAnnouncement(int event_type) {
    if (announcement_ha_events_ == AnnouncementHaEvents::kNormal) return false;

    if (!is_streaming_audio_ && !declining_question_) {
        // The cancelled run may start or finish on HA after playback takes over.
        if (event_type == kEvtRunStart) {
            announcement_ha_events_ = AnnouncementHaEvents::kWaitForRunStart;
        } else if (event_type == kEvtRunEnd) {
            announcement_ha_events_ = AnnouncementHaEvents::kWaitForRequest;
        }
        return true;
    }

    // HA finishes the previous run before announcing the next RUN_START. A
    // cancelled request that never started need not send RUN_END at all.
    if (event_type != kEvtRunStart) {
        // Wake verification can accept/reject a new request before RUN_START.
        if (announcement_ha_events_ == AnnouncementHaEvents::kWaitForRequest &&
            wake_verification_deadline_ != std::chrono::steady_clock::time_point{} &&
            (event_type == ::VOICE_ASSISTANT_WAKE_WORD_END ||
             event_type == ::VOICE_ASSISTANT_WAKE_WORD_REJECTED || event_type == kEvtError)) {
            return false;
        }
        if (event_type == kEvtRunEnd) {
            announcement_ha_events_ = AnnouncementHaEvents::kWaitForRequest;
        }
        return true;
    }
    announcement_ha_events_ = AnnouncementHaEvents::kNormal;
    return false;
}

void Satellite::OnVoiceEvent(
    int event_type,
    const std::vector<std::pair<std::string, std::string>>& data) {
    if (IgnoreHaEventAfterAnnouncement(event_type)) return;
    if (declining_question_) {
        if (event_type == kEvtRunStart && state_.broadcast) {
            ::VoiceAssistantRequest stop;
            stop.set_start(false);
            state_.broadcast(lva::proto::kIdVoiceAssistantRequest, stop);
        } else if (event_type == kEvtRunEnd) {
            declining_question_ = false;
            ha_run_started_ = false;
        }
        return;
    }
    if (wake_audio_subscription_revision_ &&
        *wake_audio_subscription_revision_ != state_.voice_subscription_revision) {
        ResetHaPipeline("HA wake audio subscription changed");
        return;
    }
    // An event (including RUN_START) may arrive after the settle path disarmed
    // the previous deadline. Restore protection for an active HA turn, rather
    // than requiring the old watchdog to still be armed. Local voice and
    // speech playback have their own completion paths.
    if (pipeline_active_ && !speech_active_ && !UseLocalInput() &&
        !ha_user_speaking_) {
        ArmHaWatchdog(kHaEventTimeout);
    }
    if (wake_verification_deadline_ != std::chrono::steady_clock::time_point{}) {
        if (event_type == ::VOICE_ASSISTANT_WAKE_WORD_END) {
            ++state_.voice_diagnostics.checks_accepted;
            EndCheckedWake("", true);
            return;
        }
        if (event_type == ::VOICE_ASSISTANT_WAKE_WORD_REJECTED || event_type == kEvtError) {
            if (event_type == kEvtError) ++state_.voice_diagnostics.check_errors;
            else ++state_.voice_diagnostics.checks_rejected;
            EndCheckedWake(event_type == kEvtError ? "HA error during wake word verification"
                                                    : "wake word rejected by HA",
                           false, false);
            return;
        }
    }
    // STT_START follows phrase acceptance, which wake verification may delay.
    // RUN_START provides a fallback for servers that omit STT_START.
    if (is_streaming_audio_ && !active_wake_phrase_.empty() &&
        (event_type == kEvtRunStart || event_type == ::VOICE_ASSISTANT_STT_START)) {
        ha_phrase_ready_at_ = std::chrono::steady_clock::now() + kHaWakeCooldown;
    }
    switch (event_type) {
        case kEvtRunStart:
            ha_run_started_ = true;
            LVA_LOGD(kTag, "RUN_START");
            // Some pipelines deliver a TTS URL here; capture if present.
            for (const auto& [k, v] : data) {
                if (k == "url") tts_url_ = v;
            }
            tts_played_           = false;
            continue_conversation_ = false;
            break;

        case kEvtError: {
            std::string code, message;
            for (const auto& [k, v] : data) {
                if      (k == "code")    code    = v;
                else if (k == "message") message = v;
            }
            const bool run_taken_by_other = (code == kDuplicateWakeUpCode);
            if (run_taken_by_other) {
                LVA_LOGI(kTag,
                         "run taken by another satellite; ending turn quietly");
            } else {
                LVA_LOGW(kTag, "voice ERROR event: code=%s message=%s",
                         code.empty()    ? "(none)" : code.c_str(),
                         message.empty() ? "(none)" : message.c_str());
                lva::tr::Show(lva::tr::LedState::Error);
            }
            StopAudioStreaming();
            DisarmHaWatchdog();
            pipeline_active_       = false;
            continue_conversation_ = false;
            if (wake_sound_pending_.exchange(false, std::memory_order_acq_rel) &&
                LocalVoiceEnabled()) {
                local_.stt->Cancel();
            }
            Unduck();
            if (run_taken_by_other) {
                lva::tr::Show(lva::tr::LedState::Idle);
            }
            break;
        }

        case kEvtSttVadStart:
            if (pipeline_active_ && is_streaming_audio_ &&
                !speech_active_ && !UseLocalInput()) {
                ha_user_speaking_ = true;
                ha_wait_deadline_ = {};
                ha_deadline_ = {};
                LVA_LOGD(kTag, "STT_VAD_START — waiting for speech end");
            }
            break;

        case kEvtSttVadEnd:
            if (!pipeline_active_ || !is_streaming_audio_ ||
                speech_active_ || UseLocalInput()) break;
            // Start a fresh transcription wait once. Duplicate VAD_END
            // events must not postpone a stuck recognizer indefinitely.
            ha_vad_end_at_ = std::chrono::steady_clock::now();
            if (ha_audio_delivered_) {
                LVA_LOGD(kTag, "last audio queued -> VAD_END: %.1f ms",
                         std::chrono::duration<double, std::milli>(
                             ha_vad_end_at_ - ha_last_audio_at_).count());
            }
            ha_wait_deadline_ = ha_vad_end_at_ + kHaTranscriptionTimeout;
            ArmHaWatchdog(kHaEventTimeout);
            LVA_LOGD(kTag, "STT_VAD_END — stop streaming; waiting for transcription");
            StopAudioStreaming();
            lva::tr::Show(lva::tr::LedState::Thinking);
            break;

        case kEvtSttEnd:
            if (wake_prefix_) wake_prefix_->Clear();
            if (!pipeline_active_ || speech_active_ || UseLocalInput()) break;
            ha_wait_deadline_ = {};
            ArmHaWatchdog(kHaEventTimeout);
            if (ha_stt_end_at_ == std::chrono::steady_clock::time_point{}) {
                ha_stt_end_at_ = std::chrono::steady_clock::now();
                if (ha_vad_end_at_ != std::chrono::steady_clock::time_point{}) {
                    state_.voice_diagnostics.transcription_ms =
                        std::chrono::duration<float, std::milli>(ha_stt_end_at_ - ha_vad_end_at_).count();
                    LVA_LOGD(kTag, "VAD_END -> STT_END: %.1f ms",
                             std::chrono::duration<double, std::milli>(
                                 ha_stt_end_at_ - ha_vad_end_at_).count());
                }
            }
            LVA_LOGD(kTag, "STT_END — stop streaming");
            StopAudioStreaming();
            lva::tr::Show(lva::tr::LedState::Thinking);
            break;

        case kEvtIntentStart:
            ha_wait_deadline_ = {};
            ha_user_speaking_ = false;
            if (pipeline_active_ && !speech_active_ && !UseLocalInput()) {
                ArmHaWatchdog(kHaEventTimeout);
            }
            if (pipeline_active_ && !UseLocalInput() &&
                ha_stt_end_at_ != std::chrono::steady_clock::time_point{}) {
                LVA_LOGD(kTag, "STT_END -> INTENT_START: %.2f ms",
                         std::chrono::duration<double, std::milli>(
                             std::chrono::steady_clock::now() - ha_stt_end_at_).count());
            }
            LVA_LOGD(kTag, "INTENT_START");
            if (state_.preferences.thinking_sound != 0 &&
                announce_player_ != nullptr) {
                LVA_LOGI(kTag, "playing thinking sound");
                wake_sound_pending_ = false;
                PlayForeground(kThinkingSoundPath, {});
            }
            break;

        case kEvtIntentEnd:
            for (const auto& [k, v] : data) {
                if (k == "continue_conversation" && v == "1" &&
                    !(ha_question_answer_ && state_.RequestedVoiceBackend() != "ha")) {
                    continue_conversation_ = true;
                }
            }
            LVA_LOGD(kTag, "INTENT_END (continue=%d)",
                     continue_conversation_ ? 1 : 0);
            break;

        case kEvtIntentProgress:
            for (const auto& [k, v] : data) {
                if (k == "tts_start_streaming" && v == "1") {
                    LVA_LOGD(kTag, "INTENT_PROGRESS: early TTS start");
                    PlayTts();
                }
            }
            break;

        case kEvtTtsEnd:
            for (const auto& [k, v] : data) {
                if (k == "url") tts_url_ = v;
            }
            LVA_LOGI(kTag, "TTS_END — tts_url=%s", tts_url_.c_str());
            PlayTts();
            break;

        case kEvtRunEnd:
            if (wake_prefix_) wake_prefix_->Clear();
            ha_run_started_ = false;
            if (!pipeline_active_) {
                LVA_LOGD(kTag, "ignoring RUN_END for an inactive pipeline");
                break;
            }
            for (const auto& [k, v] : data) {
                if (k == "continue_conversation" && v == "1" &&
                    !(ha_question_answer_ && state_.RequestedVoiceBackend() != "ha")) {
                    continue_conversation_ = true;
                }
            }
            LVA_LOGI(kTag, "RUN_END (continue=%d tts_played=%d)",
                     continue_conversation_ ? 1 : 0,
                     tts_played_ ? 1 : 0);
            StopAudioStreaming();
            if (!tts_played_) {
                if (continue_conversation_ && !state_.mic_muted.load(std::memory_order_relaxed)) {
                    ScheduleContinuedListening("RUN_END without TTS");
                } else {
                    ha_question_answer_ = false;
                    DisarmHaWatchdog();
                    pipeline_active_ = false;
                    active_wake_phrase_.clear();
                    lva::tr::Show(lva::tr::LedState::Idle);
                    Unduck();
                }
            }
            break;

        default:
            LVA_LOGD(kTag, "voice event %d", event_type);
            break;
    }
}

bool Satellite::VerificationRequested() const {
    return !LocalVoiceEnabled() && state_.RequestedVoiceBackend() == "ha" &&
           !pipeline_active_ && !timer_ringing_ && state_.wants_wake_word_audio &&
           state_.wants_wake_word_audio();
}

bool Satellite::PlaybackActive() const {
    return music_player_->State() == lva::audio::PlayerState::kPlaying ||
           (announce_player_ && announce_player_->State() == lva::audio::PlayerState::kPlaying) ||
           (sendspin_playing_ && sendspin_playing_()) ||
           lva::audio::g_speaker_playing.load(std::memory_order_relaxed);
}

lva::audio::WakeMode Satellite::CurrentWakeMode() const {
    // Foreground TTS/announcements take priority over ducked music.
    if (announce_player_ && announce_player_->State() == lva::audio::PlayerState::kPlaying)
        return lva::audio::WakeMode::kAnnouncement;
    if (PlaybackActive()) return lva::audio::WakeMode::kPlayback;
    if (VerificationRequested()) return lva::audio::WakeMode::kVerified;
    return lva::audio::WakeMode::kIdle;
}

void Satellite::RefreshWakeCutoffs() {
    wake_mode_ = CurrentWakeMode();
    lva::audio::ApplyWakeCutoffs(engine_, shadow_engine_, state_.preferences, state_.wake_cutoffs, wake_mode_);
}

void Satellite::OnLoopTick() {
    const auto mode = CurrentWakeMode();
    if (mode != wake_mode_) {
        wake_mode_ = mode;
        lva::audio::ApplyWakeCutoffs(engine_, shadow_engine_, state_.preferences, state_.wake_cutoffs, mode);
    }
    if (question_answer_at_ != std::chrono::steady_clock::time_point{} &&
        std::chrono::steady_clock::now() >= question_answer_at_) FinishSpeech(true);
    if (declining_question_ && std::chrono::steady_clock::now() >= decline_deadline_) {
        LVA_LOGW(kTag, "HA did not finish the declined question");
        declining_question_ = false;
        DiscardHaEventsForAnnouncement();
        if (state_.broadcast) {
            ::VoiceAssistantRequest stop;
            stop.set_start(false);
            state_.broadcast(lva::proto::kIdVoiceAssistantRequest, stop);
        }
    }
    PollWakeConfiguration();
    std::optional<PendingWake> wake;
    {
        std::lock_guard<std::mutex> lock(pending_wake_mutex_);
        wake.swap(pending_wake_);
    }
    if (wake) {
        StartPipeline(*wake);
    }

    if (pending_stop_.exchange(false, std::memory_order_acq_rel)) {
        ProcessStopDetected();
    }

    // Open the mic for a continued conversation once the settle delay elapses.
    const auto listen_at = continue_listen_at_ns_.load(std::memory_order_acquire);
    if (listen_at != 0) {
        const auto now_ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
        if (now_ns >= listen_at) {
            continue_listen_at_ns_.store(0, std::memory_order_relaxed);
            if (!pipeline_active_ || !continue_conversation_ || speech_active_) {
                LVA_LOGD(kTag, "continued conversation skipped: turn ended or speech active");
            } else if (state_.mic_muted.load(std::memory_order_relaxed)) {
                LVA_LOGD(kTag, "continued conversation skipped: muted");
                pipeline_active_ = false;
                continue_conversation_ = false;
                active_wake_phrase_.clear();
                lva::tr::Show(lva::tr::LedState::Idle);
                Unduck();
            } else {
                if (!buffering_followup_) LVA_LOGI(kTag, "settle delay elapsed — listening");
                BeginListening();
            }
        }
    }

    PollLocalVoice();
    PollLocalTts();

    if (is_streaming_audio_ &&
        (!state_.has_voice_client ||
         !state_.has_voice_client())) {
        ResetHaPipeline("HA disconnected during voice pipeline");
    }

    CheckHaWatchdog();
    if (wake_prefix_) wake_prefix_->Expire();
    UpdateMusicDucking();
    PumpAudioToHa();
}

void Satellite::ArmHaWatchdog(std::chrono::steady_clock::duration timeout) {
    ha_deadline_ = std::chrono::steady_clock::now() + timeout;
}

void Satellite::CheckHaWatchdog() {
    if (!pipeline_active_ || speech_active_) {
        DisarmHaWatchdog();
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (wake_verification_deadline_ != std::chrono::steady_clock::time_point{} &&
        now >= wake_verification_deadline_) {
        ++state_.voice_diagnostics.check_errors;
        EndCheckedWake("HA wake word verification timed out", false);
        return;
    }
    if (ha_user_speaking_) {
        if (ha_last_audio_at_ != std::chrono::steady_clock::time_point{} &&
            now - ha_last_audio_at_ >= kHaAudioStallTimeout) {
            ResetHaPipeline("microphone audio delivery stalled");
        }
        return;
    }
    if (ha_wait_deadline_ != std::chrono::steady_clock::time_point{} &&
        now >= ha_wait_deadline_) {
        ResetHaPipeline(is_streaming_audio_
                            ? "no speech start from HA within 60 s"
                            : "HA transcription exceeded 60 s");
    } else if (ha_deadline_ != std::chrono::steady_clock::time_point{} &&
               now >= ha_deadline_) {
        ResetHaPipeline("no voice event from HA");
    }
}

void Satellite::ResetHaPipeline(const char* reason, bool notify_ha) {
    if (wake_prefix_) wake_prefix_->Clear();
    ha_question_answer_ = false;
    DisarmHaWatchdog();
    StopAudioStreaming();
    if (notify_ha) {
        LVA_LOGW(kTag, "resetting voice pipeline: %s", reason);
        if (state_.broadcast) {
            ::VoiceAssistantRequest req;
            req.set_start(false);
            state_.broadcast(lva::proto::kIdVoiceAssistantRequest, req);
        }
    } else {
        LVA_LOGD(kTag, "%s", reason);
    }
    pipeline_active_       = false;
    continue_conversation_ = false;
    wake_sound_pending_    = false;
    active_wake_phrase_.clear();
    continue_listen_at_ns_.store(0, std::memory_order_relaxed);
    Unduck();
    lva::tr::Show(lva::tr::LedState::Idle);
}

void Satellite::OnVoiceUnsubscribed() {
    state_.voice_diagnostics.ClearTurn();
    // Core briefly unsubscribes to update wake-audio flags on a live socket.
    // Release input, remote actions and queued configuration right away; a
    // foreground playback retains its own completion destination.
    wake_configuration_cancel_ = true;
    next_wake_configuration_.reset();
    deferred_configuration_request_.reset();
    declining_question_ = false;
    ha_question_answer_ = false;
    ha_run_started_ = false;
    announcement_ha_events_ = AnnouncementHaEvents::kNormal;
    StopAudioStreaming();
    mic_ring_.KeepLatest(0);
    {
        std::lock_guard lock(pending_wake_mutex_);
        pending_wake_.reset();
    }
    if (local_phase_ == LocalPhase::kListening && local_.stt) local_.stt->Cancel();
    local_phase_ = LocalPhase::kIdle;
    pending_call_id_ = 0;
    conversation_id_.clear();
    continue_listen_at_ns_.store(0, std::memory_order_relaxed);
    DisarmHaWatchdog();
    if (speech_active_) {
        if (local_speech_) continue_conversation_ = false;
        return;
    }

    ha_question_prompt_ = false;
    continue_conversation_ = false;
    if (wake_sound_pending_.exchange(false) && announce_player_) StopForeground();
    if (pipeline_active_.exchange(false)) {
        active_wake_phrase_.clear();
        tts_url_.clear();
        tts_played_ = false;
        Unduck();
        if (!timer_ringing_) lva::tr::Show(lva::tr::LedState::Idle);
    }
}

void Satellite::OnDisconnected() {
    state_.voice_diagnostics.ClearTurn();
    question_answer_at_ = {};
    speech_receipt_ = {};
    declining_question_ = false;
    ha_question_prompt_ = false;
    ha_question_answer_ = false;
    wake_configuration_cancel_ = true;
    next_wake_configuration_.reset();
    deferred_configuration_request_.reset();
    LVA_LOGI(kTag, "HA disconnected — resetting pipeline state");
    ha_run_started_ = false;
    announcement_ha_events_ = AnnouncementHaEvents::kNormal;
    StopAudioStreaming();
    mic_ring_.KeepLatest(0);
    {
        std::lock_guard<std::mutex> lock(pending_wake_mutex_);
        pending_wake_.reset();
    }
    DisarmHaWatchdog();
    CancelLocalTurn();
    StopTimerRing();
    pipeline_active_       = false;
    continue_conversation_ = false;
    speech_active_         = false;
    active_wake_phrase_.clear();
    wake_sound_pending_    = false;
    continue_listen_at_ns_.store(0, std::memory_order_relaxed);
    Unduck();
    lva::tr::Show(lva::tr::LedState::Idle);
    if (announce_player_) StopForeground();
    if (music_player_) music_player_->Stop();
    tts_url_.clear();
    tts_played_ = false;
}

void Satellite::CancelMicrophoneInput() {
    if (wake_prefix_) wake_prefix_->Clear();
    state_.voice_diagnostics.ClearTurn();
    const bool was_streaming = is_streaming_audio_.load(std::memory_order_relaxed);
    const bool was_waking = wake_sound_pending_.exchange(false, std::memory_order_acq_rel);
    const bool was_settling = continue_listen_at_ns_.exchange(0, std::memory_order_acq_rel) != 0;
    const bool was_local_listening = local_phase_ == LocalPhase::kListening;
    conversation_id_.clear();
    {
        std::lock_guard<std::mutex> lock(pending_wake_mutex_);
        pending_wake_.reset();
    }
    mic_ring_.KeepLatest(0);
    pending_stop_.store(false, std::memory_order_release);
    StopAudioStreaming();
    continue_conversation_ = false;
    if ((was_waking || was_local_listening) && local_.stt) {
        local_.stt->Cancel();
        local_phase_ = LocalPhase::kIdle;
    }
    if (question_answer_at_ != std::chrono::steady_clock::time_point{}) FinishSpeech(true);
    if (ha_question_answer_ && (was_settling || was_streaming)) {
        DeclineHaQuestion(was_streaming);
    } else if (was_streaming && state_.broadcast) {
        ::VoiceAssistantRequest request;
        request.set_start(false);
        state_.broadcast(lva::proto::kIdVoiceAssistantRequest, request);
    }
    // Cancel microphone input, not output. Keep synthesis, playback and
    // already-submitted intent processing alive so they finish normally.
    if ((was_streaming || was_waking || was_settling || was_local_listening) &&
        !speech_active_) {
        DisarmHaWatchdog();
        pipeline_active_ = false;
        active_wake_phrase_.clear();
        Unduck();
        lva::tr::Show(lva::tr::LedState::Idle);
    }
}

void Satellite::EnableLocalVoice(LocalVoiceConfig cfg) {
    local_ = std::move(cfg);
    LVA_LOGI(kTag, "local voice backend enabled (stt=%s tts=%s agent=%s)",
             local_.stt != nullptr ? "yes" : "no",
             local_.tts != nullptr ? "yes" : "no",
             local_.conversation_agent.empty()
                 ? "(default)" : local_.conversation_agent.c_str());
}

void Satellite::StopLocalVoice() {
    if (pending_tts_ || !tts_playback_path_.empty()) {
        if (announce_player_) StopForeground();
        speech_active_ = false;
    }
    CancelLocalTurn();
    if (local_.tts) local_.tts->Stop();
    local_ = {};
}

void Satellite::BeginLocalListening(bool include_wake_audio, bool guard_wake_chime) {
    if (!local_.stt->Ready()) {
        LVA_LOGW(kTag, "local STT not ready yet");
        continue_conversation_ = false;
        SpeakLocal(kLocalSttUnavailable);
        return;
    }
    LVA_LOGI(kTag, "local STT listening");
    lva::tr::Show(lva::tr::LedState::Listening);
    local_.stt->BeginUtterance(include_wake_audio, guard_wake_chime);
    local_phase_ = LocalPhase::kListening;
}

void Satellite::PollLocalVoice() {
    if (!LocalVoiceEnabled()) return;

    if (local_phase_ == LocalPhase::kListening) {
        auto text = local_.stt->TakeResult();
        if (!text) return;
        if (text->empty()) {
            LVA_LOGI(kTag, "local STT heard nothing; ending turn");
            local_phase_ = LocalPhase::kIdle;
            continue_conversation_ = false;
            FinishLocalTurn();
            return;
        }
        lva::tr::Show(lva::tr::LedState::Thinking);
        if (state_.preferences.thinking_sound != 0 &&
            announce_player_ != nullptr) {
            PlayForeground(kThinkingSoundPath, {});
        }
        SendConversationRequest(*text);
        return;
    }

    if (local_phase_ == LocalPhase::kWaitingIntent &&
        std::chrono::steady_clock::now() >= intent_deadline_) {
        LVA_LOGW(kTag, "conversation.process timed out (call_id=%u); check "
                       "that 'Allow the device to perform Home Assistant "
                       "actions' is enabled for this device in HA",
                 pending_call_id_);
        pending_call_id_ = 0;
        local_phase_     = LocalPhase::kIdle;
        continue_conversation_ = false;
        SpeakLocal(kLocalIntentFailed);
    }
}

void Satellite::SendConversationRequest(const std::string& text) {
    if (!state_.broadcast || !state_.has_voice_client ||
        !state_.has_voice_client()) {
        LVA_LOGW(kTag, "no connected HA client; cannot process '%s'",
                 text.c_str());
        local_phase_ = LocalPhase::kIdle;
        continue_conversation_ = false;
        SpeakLocal(kLocalNoConnection);
        return;
    }

    ::HomeassistantActionRequest req;
    req.set_service("conversation.process");
    auto add = [&req](const char* key, const std::string& value) {
        auto* kv = req.add_data();
        kv->set_key(key);
        kv->set_value(value);
    };
    add("text", text);
    add("language", local_.language);
    if (!local_.conversation_agent.empty()) {
        add("agent_id", local_.conversation_agent);
    }
    if (!conversation_id_.empty()) {
        add("conversation_id", conversation_id_);
    }

    pending_call_id_ = next_call_id_++;
    if (next_call_id_ == 0) next_call_id_ = 1;  // 0 means "no response"
    req.set_call_id(pending_call_id_);
    req.set_wants_response(true);

    local_phase_     = LocalPhase::kWaitingIntent;
    intent_deadline_ = std::chrono::steady_clock::now() + kIntentTimeout;
    LVA_LOGI(kTag, "conversation.process '%s' (call_id=%u)", text.c_str(),
             pending_call_id_);
    if (!state_.broadcast(lva::proto::kIdHomeassistantActionRequest, req)) {
        LVA_LOGW(kTag, "conversation.process request was not delivered");
        pending_call_id_ = 0;
        local_phase_ = LocalPhase::kIdle;
        continue_conversation_ = false;
        SpeakLocal(kLocalNoConnection);
    }
}

void Satellite::OnActionResponse(std::uint32_t call_id, bool success,
                                 const std::string& error_message,
                                 const std::string& response_data) {
    if (call_id == 0 || call_id != pending_call_id_ ||
        local_phase_ != LocalPhase::kWaitingIntent) {
        LVA_LOGD(kTag, "ignoring action response call_id=%u", call_id);
        return;
    }
    pending_call_id_ = 0;
    local_phase_     = LocalPhase::kIdle;

    if (!success) {
        LVA_LOGW(kTag, "conversation.process failed: %s",
                 error_message.c_str());
        continue_conversation_ = false;
        SpeakLocal(kLocalIntentFailed);
        return;
    }

    const ConversationReply reply = ParseConversationReply(response_data);
    if (!reply.conversation_id.empty()) {
        conversation_id_ = reply.conversation_id;
    }
    continue_conversation_ = reply.continue_conversation;
    LVA_LOGI(kTag, "conversation reply (continue=%d): '%s'",
             reply.continue_conversation ? 1 : 0, reply.speech.c_str());

    if (reply.speech.empty()) {
        FinishLocalTurn();
        return;
    }
    SpeakLocal(reply.speech);
}

void Satellite::CancelLocalTts(bool timed_out) {
    pending_tts_.reset();
    if (local_.tts) local_.tts->Cancel(timed_out);
    if (!tts_playback_path_.empty()) {
        std::error_code ec;
        std::filesystem::remove(tts_playback_path_, ec);
        tts_playback_path_.clear();
    }
}

void Satellite::PollLocalTts() {
    if (!local_.tts) return;
    // Consume a completed result first: a delayed main-loop tick must not
    // discard a successful job just because its old deadline has elapsed.
    auto result = local_.tts->TakeResult();
    if (!result) {
        if (!pending_tts_) return;
        if (const auto progress = local_.tts->ProgressAt(pending_tts_->generation)) {
            pending_tts_->deadline = std::max(pending_tts_->deadline,
                                             *progress + kLocalTtsStallTimeout);
        }
        if (std::chrono::steady_clock::now() < pending_tts_->deadline) return;
        // The worker may publish a result/progress between the reads above.
        // Recheck and invalidate the generation atomically before falling back.
        if (!local_.tts->TryCancelStalled(pending_tts_->generation,
                                         kLocalTtsStallTimeout)) return;

        auto pending = std::move(*pending_tts_);
        LVA_LOGW(kTag, "local TTS made no progress for 60 s (job=%llu); cancelling synthesis",
                 static_cast<unsigned long long>(pending.generation));
        CancelLocalTts(true);
        if (!local_speech_ && !pending.fallback_media_id.empty() &&
            speech_active_ && pipeline_active_) {
            LVA_LOGW(kTag, "local TTS stalled; falling back to announcement media: %s",
                     pending.fallback_media_id.c_str());
            PlayAnnouncementMedia(pending.fallback_media_id, pending.preannounce_media_id);
            return;
        }
        continue_conversation_ = false;
        continue_listen_at_ns_.store(0, std::memory_order_relaxed);
        if (local_speech_) {
            speech_active_ = false;
            local_speech_ = false;
            FinishLocalTurn();
        } else {
            FinishSpeech(false);
        }
        return;
    }
    const bool current = pending_tts_ && result->generation == pending_tts_->generation;
    if (!current ||
        !speech_active_ || !pipeline_active_) {
        std::error_code ec;
        if (!result->path.empty()) std::filesystem::remove(result->path, ec);
        if (current) {
            CancelLocalTts();
            continue_conversation_ = false;
            FinishSpeech(false);
        }
        return;
    }
    auto pending = std::move(*pending_tts_);
    pending_tts_.reset();
    if (result->path.empty()) {
        LVA_LOGW(kTag, "local TTS failed (job=%llu)",
                 static_cast<unsigned long long>(result->generation));
        if (local_speech_) {
            speech_active_ = false;
            local_speech_ = false;
            continue_conversation_ = false;
            FinishLocalTurn();
        } else {
            PlayAnnouncementMedia(pending.fallback_media_id,
                                  pending.preannounce_media_id);
        }
        return;
    }
    tts_playback_path_ = std::move(result->path);
    PlayAnnouncementMedia(tts_playback_path_, pending.preannounce_media_id);
}

void Satellite::SpeakLocal(const std::string& text) {
    if (!local_.tts || announce_player_ == nullptr || text.empty()) {
        continue_conversation_ = false;
        FinishLocalTurn();
        return;
    }
    if (timer_ringing_) StopTimerRing();
    StopForeground();  // Stop the thinking sound before synthesis.
    CancelLocalTts();
    continue_listen_at_ns_.store(0, std::memory_order_relaxed);
    const auto generation = local_.tts->Submit(text);
    if (generation == 0) {
        LVA_LOGW(kTag, "local TTS unavailable or recovering; ending turn");
        continue_conversation_ = false;
        FinishLocalTurn();
        return;
    }
    pending_tts_ = PendingTts{generation, {}, {},
        std::chrono::steady_clock::now() + kLocalTtsStallTimeout};
    lva::tr::Show(lva::tr::LedState::Thinking);
    pipeline_active_ = true;
    speech_active_ = true;
    local_speech_  = true;
    DisarmHaWatchdog();
}

void Satellite::FinishLocalTurn() {
    if (continue_conversation_ && ScheduleContinuedListening("local turn done")) return;
    DisarmHaWatchdog();
    continue_conversation_ = false;
    continue_listen_at_ns_.store(0, std::memory_order_relaxed);
    conversation_id_.clear();
    pipeline_active_ = false;
    active_wake_phrase_.clear();
    lva::tr::Show(lva::tr::LedState::Idle);
    Unduck();
    ::malloc_trim(0);
}

void Satellite::CancelLocalTurn() {
    CancelLocalTts();
    if (!LocalVoiceEnabled()) return;
    if (local_phase_ != LocalPhase::kIdle) {
        LVA_LOGI(kTag, "local turn cancelled");
    }
    local_.stt->Cancel();
    local_phase_     = LocalPhase::kIdle;
    pending_call_id_ = 0;
    conversation_id_.clear();
}

void Satellite::PollWakeConfiguration() {
    if (wake_configuration_.valid()) {
        if (state_.network_policy.Generation() != wake_configuration_generation_)
            wake_configuration_cancel_.store(true, std::memory_order_release);
        if (wake_configuration_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        try {
            auto result = wake_configuration_.get();
            if (!wake_configuration_cancel_) ApplyWakeConfiguration(std::move(result));
        } catch (const std::exception& e) {
            if (!wake_configuration_cancel_) state_.NotifyHa("wake_model", "Wake word model", e.what());
        }
    }
    if (next_wake_configuration_) {
        auto ids = std::move(*next_wake_configuration_);
        next_wake_configuration_.reset();
        const auto external = external_wake_words_;
        const auto dir = state_.wakeword_dir;
        wake_configuration_cancel_ = false;
        wake_configuration_generation_ = state_.network_policy.Generation();
        try {
            wake_configuration_ = std::async(std::launch::async,
                [this, ids = std::move(ids), external, dir] {
                    WakeConfigurationResult result;
                    for (const auto& id : ids) {
                        if (wake_configuration_cancel_) break;
                        if (!lva::audio::ValidWakeId(id)) { ++result.failures; break; }
                        auto& selection = result.selection;
                        if (std::find(selection.ids.begin(), selection.ids.end(), id) != selection.ids.end())
                            continue;
                        if (selection.ids.size() == 2) { ++result.failures; break; }
                        auto path = lva::audio::FindWakeConfig(dir, id);
                        if (path.empty()) {
                            const auto it = external.find(id);
                            if (it != external.end())
                                path = lva::audio::DownloadExternalWakeWord(it->second, dir,
                                    state_.network_policy, &wake_configuration_cancel_);
                        }
                        if (path.empty() || !lva::audio::LoadWakeSlot(selection, path, shadow_engine_ != nullptr)) {
                            ++result.failures;
                            break;
                        }
                    }
                    return result;
                });
        } catch (const std::exception& e) {
            state_.NotifyHa("wake_model", "Wake word model", e.what());
        }
    } else if (deferred_configuration_request_) {
        auto req = std::move(deferred_configuration_request_);
        HandleMessage(lva::proto::kIdVoiceAssistantConfigurationRequest, *req);
    }
}

void Satellite::ApplyWakeConfiguration(WakeConfigurationResult result) {
    const int load_failures = result.failures;
    if (!load_failures) {
        // Join in-flight detector callbacks before retiring the old selection.
        engine_.Stop();
        if (shadow_engine_) shadow_engine_->Stop();
        {
            std::lock_guard<std::mutex> lock(pending_wake_mutex_);
            pending_wake_.reset();
        }
        lva::audio::InstallWakeSelection(std::move(result.selection), engine_, shadow_engine_, state_.preferences);
        RefreshWakeCutoffs();
        engine_.DiscardCaptureHistory();
        engine_.Start();
        if (shadow_engine_) {
            shadow_engine_->DiscardCaptureHistory();
            shadow_engine_->Start();
        }
        state_.SavePreferences();
        if (state_.broadcast) {
            const auto sink = [&](std::uint32_t id,
                                  const ::google::protobuf::MessageLite& m) {
                state_.broadcast(id, m);
            };
            for (const auto& entity : state_.entities) {
                entity->OnSubscribeStates(sink);
            }
        }
    } else {
        LVA_LOGW(kTag, "SetConfiguration: no valid models "
                       "(%d failures); keeping current set",
                 load_failures);
    }

    if (load_failures) state_.NotifyHa("wake_model", "Wake word model",
        "Some wake word models could not be loaded. When background internet is disabled, "
        "uncached models must be available from a local server without a public redirect.");
}

bool Satellite::HandleMessage(std::uint32_t msg_type_id,
                              const ::google::protobuf::MessageLite& msg) {
    using namespace lva::proto;

    switch (msg_type_id) {
        case kIdVoiceAssistantConfigurationRequest: {
            // Answer after the pending async model change, so HA's read
            // following SET does not immediately overwrite its new choice.
            if (wake_configuration_.valid() || next_wake_configuration_) {
                deferred_configuration_request_.reset(msg.New());
                deferred_configuration_request_->CheckTypeAndMergeFrom(msg);
                return true;
            }
            const auto& cfg_req =
                static_cast<const ::VoiceAssistantConfigurationRequest&>(msg);

            ::VoiceAssistantConfigurationResponse resp;
            resp.set_max_active_wake_words(2);

            auto available = lva::audio::ScanAvailableWakeWords(state_.wakeword_dir);
            const auto preferred = state_.wakeword_dir.filename();
            const auto other_dir = state_.wakeword_dir.parent_path() /
                (preferred == "openwakeword" ? "microwakeword" : "openwakeword");
            for (auto& info : lva::audio::ScanAvailableWakeWords(other_dir)) {
                if (std::none_of(available.begin(), available.end(),
                                 [&](const auto& known) { return known.id == info.id; }))
                    available.push_back(std::move(info));
            }
            for (const auto& info : available) {
                auto* ww = resp.add_available_wake_words();
                ww->set_id(info.id);
                ww->set_wake_word(info.wake_word);
                for (const auto& lang : info.trained_languages) {
                    ww->add_trained_languages(lang);
                }
            }

            external_wake_words_.clear();
            for (int i = 0; i < cfg_req.external_wake_words_size(); ++i) {
                const auto& eww = cfg_req.external_wake_words(i);
                if (eww.model_type() != "micro") {
                    LVA_LOGD(kTag, "skipping external wake word '%s' "
                                   "(type=%s, not micro)",
                             eww.id().c_str(), eww.model_type().c_str());
                    continue;
                }

                lva::audio::ExternalWakeWordInfo info;
                info.id         = eww.id();
                info.wake_word  = eww.wake_word();
                info.model_type = eww.model_type();
                info.model_size = eww.model_size();
                info.model_hash = eww.model_hash();
                info.url        = eww.url();
                for (int l = 0; l < eww.trained_languages_size(); ++l) {
                    info.trained_languages.push_back(eww.trained_languages(l));
                }

                auto* ww = resp.add_available_wake_words();
                ww->set_id(info.id);
                ww->set_wake_word(info.wake_word);
                for (const auto& lang : info.trained_languages) {
                    ww->add_trained_languages(lang);
                }

                external_wake_words_.emplace(eww.id(), std::move(info));
            }

            const auto micro = engine_.SnapshotModels();
            const auto open = engine_.SnapshotOpenModels();
            for (const auto& id : state_.preferences.active_wake_words) {
                const auto loaded = [&](const auto& model) { return model->config().id == id; };
                if (id && (std::any_of(micro.begin(), micro.end(), loaded) ||
                           std::any_of(open.begin(), open.end(), loaded)))
                    resp.add_active_wake_words(*id);
            }

            if (state_.broadcast) {
                state_.broadcast(kIdVoiceAssistantConfigurationResponse,
                                 resp);
            }
            LVA_LOGI(kTag, "ConfigurationRequest: %d available "
                           "(%zu external), %d active",
                     resp.available_wake_words_size(),
                     external_wake_words_.size(),
                     resp.active_wake_words_size());
            return true;
        }

        case kIdVoiceAssistantSetConfiguration: {
            const auto& req = static_cast<const ::VoiceAssistantSetConfiguration&>(msg);
            next_wake_configuration_ = std::vector<std::string>(
                req.active_wake_words().begin(), req.active_wake_words().end());
            if (wake_configuration_.valid()) wake_configuration_cancel_ = true;
            PollWakeConfiguration();
            return true;
        }

        case kIdVoiceAssistantEventResponse: {
            const auto& ev =
                static_cast<const ::VoiceAssistantEventResponse&>(msg);
            std::vector<std::pair<std::string, std::string>> data;
            data.reserve(ev.data_size());
            for (int i = 0; i < ev.data_size(); ++i) {
                const auto& kv = ev.data(i);
                data.emplace_back(kv.name(), kv.value());
            }
            OnVoiceEvent(static_cast<int>(ev.event_type()), data);
            return true;
        }

        case kIdVoiceAssistantTimerEventResponse: {
            const auto& timer_msg =
                static_cast<const ::VoiceAssistantTimerEventResponse&>(msg);
            const auto event = timer_msg.event_type();
            const auto& timer_id = timer_msg.timer_id();
            if (event == ::VOICE_ASSISTANT_TIMER_FINISHED) {
                StartTimerRing(timer_id);
            } else if (event == ::VOICE_ASSISTANT_TIMER_CANCELLED &&
                       timer_ringing_ && timer_id == ringing_timer_id_) {
                LVA_LOGI(kTag, "TIMER_CANCELLED — stopping ring (timer_id=%s)", timer_id.c_str());
                StopTimerRing();
            }
            return true;
        }

        case kIdVoiceAssistantAnnounceRequest: {
            const auto& ann =
                static_cast<const ::VoiceAssistantAnnounceRequest&>(msg);
            LVA_LOGI(kTag, "AnnounceRequest: media_id=%s preannounce=%s",
                     ann.media_id().c_str(),
                     ann.preannounce_media_id().c_str());
            PlayAnnounce(ann.media_id(), ann.preannounce_media_id(),
                         ann.text(), ann.start_conversation());
            return true;
        }

        case kIdVoiceAssistantResponse: {
            const auto& r = static_cast<const ::VoiceAssistantResponse&>(msg);
            if (r.error() && pipeline_active_ && !speech_active_ &&
                !UseLocalInput()) {
                ResetHaPipeline("HA could not start the pipeline");
            }
            return true;
        }

        case kIdHomeassistantActionResponse: {
            const auto& r =
                static_cast<const ::HomeassistantActionResponse&>(msg);
            OnActionResponse(r.call_id(), r.success(), r.error_message(),
                             r.response_data());
            return true;
        }

        default:
            return false;
    }
}

}  // namespace lva::satellite
