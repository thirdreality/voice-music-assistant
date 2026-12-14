#include "entities/MediaPlayerEntity.h"

#include <algorithm>
#include <cstring>

#include "audio/MicroWakeWord.h"
#include "audio/WebRtcProcessor.h"
#include "protocol/MessageRegistry.h"
#include "sendspin/SendspinHub.h"
#include "state/ServerState.h"
#include "util/Log.h"

#include "api.pb.h"

namespace lva::entities {

namespace {

constexpr const char* kTag         = "media";
constexpr const char* kObjectId    = "linux_voice_assistant_media_player";
constexpr const char* kDisplayName = "Media Player";

// aioesphomeapi MediaPlayerEntityFeature, used by HA from native API 1.11.
constexpr std::uint32_t kFeaturePause         = 1u << 0;
constexpr std::uint32_t kFeatureVolumeSet     = 1u << 2;
constexpr std::uint32_t kFeatureVolumeMute    = 1u << 3;
constexpr std::uint32_t kFeaturePlayMedia     = 1u << 9;
constexpr std::uint32_t kFeatureStop          = 1u << 12;
constexpr std::uint32_t kFeaturePlay          = 1u << 14;
constexpr std::uint32_t kFeatureBrowseMedia   = 1u << 17;
constexpr std::uint32_t kFeatureMediaAnnounce = 1u << 20;
constexpr std::uint32_t kFeatureMediaEnqueue  = 1u << 21;
constexpr std::uint32_t kFeatureFlags =
    kFeaturePause | kFeatureVolumeSet | kFeatureVolumeMute |
    kFeaturePlayMedia | kFeatureStop | kFeaturePlay | kFeatureBrowseMedia |
    kFeatureMediaAnnounce | kFeatureMediaEnqueue;

constexpr const char* kSendspinUriPrefix = "sendspin://";

bool IsActiveState(lva::audio::PlayerState state) {
    return state == lva::audio::PlayerState::kLoading ||
           state == lva::audio::PlayerState::kPlaying;
}

}  // namespace

MediaPlayerEntity::MediaPlayerEntity(std::uint32_t key,
                                     lva::state::ServerState& state,
                                     lva::audio::IAudioPlayer* player,
                                     lva::audio::IAudioPlayer* announce_player,
                                     lva::audio::WebRtcProcessor* processor)
    : Entity(key, kObjectId, kDisplayName), state_(state), announce_player_(announce_player),
      processor_(processor), player_(player) {
    if (player_ != nullptr) {
        player_->SetStateChangedCallback(
            [this](lva::audio::PlayerState s) { OnPlayerStateChanged(s); });
    }
    if (announce_player_ != nullptr && announce_player_ != player_) {
        announce_player_->SetStateChangedCallback(
            [this](lva::audio::PlayerState s) { OnPlayerStateChanged(s); });
    }
}

MediaPlayerEntity::~MediaPlayerEntity() {
    // Players outlive the entity; detach the observers that capture this.
    if (player_ != nullptr) player_->SetStateChangedCallback({});
    if (announce_player_ != nullptr && announce_player_ != player_)
        announce_player_->SetStateChangedCallback({});
}

void MediaPlayerEntity::OnPlayerStateChanged(lva::audio::PlayerState s) {
    // AEC runs only while music or TTS plays (see SetFarEndActive). Check
    // both players; either one may have triggered this callback.
    if (processor_ != nullptr) {
        auto is_active = [](lva::audio::PlayerState st) {
            return st == lva::audio::PlayerState::kLoading ||
                   st == lva::audio::PlayerState::kPlaying;
        };
        bool far_end = is_active(s);
        if (player_ != nullptr) {
            far_end = far_end || is_active(player_->State());
        }
        if (announce_player_ != nullptr) {
            far_end = far_end || is_active(announce_player_->State());
        }
        processor_->SetFarEndActive(far_end);
    }

    const auto music_state = player_ != nullptr
        ? player_->State()
        : lva::audio::PlayerState::kIdle;
    if (IsActiveState(music_state)) last_source_ = Source::kMpv;
    const bool music_finished =
        music_state == lva::audio::PlayerState::kIdle &&
        last_music_state_ != lva::audio::PlayerState::kIdle;
    last_music_state_ = music_state;
    if (sendspin_ != nullptr) {
        if (music_finished) {
            // mpv took the speaker from an open Sendspin stream; give it
            // back if the server never ended that stream.
            sendspin_->Reactivate();
        } else if (IsActiveState(music_state)) {
            sendspin_->CancelReactivate();
        }
    }

    if (voice_.foreground_playing && announce_player_ != nullptr && announce_player_ != player_) {
        voice_.foreground_playing(IsActiveState(announce_player_->State()));
    }

    const auto new_local = CurrentPlayState();
    if (new_local == play_state_) {
        return;  // no-op, don't spam HA
    }
    play_state_ = new_local;

    BroadcastState();
}

MediaPlayerEntity::PlayState MediaPlayerEntity::CurrentPlayState() const {
    const auto music_state = player_ != nullptr
        ? player_->State() : lva::audio::PlayerState::kIdle;
    const auto announce_state = announce_player_ != nullptr
        ? announce_player_->State() : lva::audio::PlayerState::kIdle;
    // Aggregate all sources: a failed announcement must not hide music or
    // Sendspin that is still playing (or an mpv source that remains paused).
    if (IsActiveState(music_state) || IsActiveState(announce_state) ||
        SendspinActive()) {
        return PlayState::kPlaying;
    } else if (music_state == lva::audio::PlayerState::kPaused ||
               announce_state == lva::audio::PlayerState::kPaused ||
               (sendspin_ && sendspin_->IsPaused())) {
        return PlayState::kPaused;
    }
    return PlayState::kIdle;
}

bool MediaPlayerEntity::IsPlaying() const {
    auto* target = CommandPlayer();
    if (target != player_) return IsActiveState(target->State());
    return SendspinActive() || (target && IsActiveState(target->State()));
}

bool MediaPlayerEntity::SendspinActive() const {
    return sendspin_ != nullptr && sendspin_->IsActive();
}

// speaker_source's target: the active source, else the last one.
bool MediaPlayerEntity::SendspinIsCommandTarget() const {
    if (sendspin_ == nullptr) return false;
    if (CommandPlayer() != player_) return false;  // HA announcement first
    return SendspinActive() || last_source_ == Source::kSendspin;
}

lva::audio::IAudioPlayer* MediaPlayerEntity::CommandPlayer() const {
    auto* announce = announce_player_;
    if (announce != nullptr) {
        const auto announce_state = announce->State();
        const bool announce_active =
            announce_state == lva::audio::PlayerState::kLoading ||
            announce_state == lva::audio::PlayerState::kPlaying ||
            announce_state == lva::audio::PlayerState::kPaused;
        const bool satellite_owns_announce =
            voice_.owns_announcement &&
            voice_.owns_announcement();
        if (announce_active && !satellite_owns_announce) return announce;
    }
    return player_;
}

void MediaPlayerEntity::PausePlayback() {
    auto* target = CommandPlayer();
    if (target == player_ && SendspinActive()) {
        sendspin_->Pause();
    } else if (target && IsActiveState(target->State())) {
        target->Pause();
    }
}

void MediaPlayerEntity::ResumePlayback() {
    auto* target = CommandPlayer();
    if (target && target->State() == lva::audio::PlayerState::kPaused &&
        (target != player_ || last_source_ != Source::kSendspin)) {
        target->Resume();
    } else if (target == player_ && sendspin_ != nullptr) {
        sendspin_->Play();
    }
}

void MediaPlayerEntity::OnSendspinActiveChanged(bool active) {
    if (active) {
        // Sendspin takes the media pipeline; stop mpv music like the
        // orchestrator stops the active source before play_uri().
        last_source_ = Source::kSendspin;
        if (player_ != nullptr &&
            player_->State() != lva::audio::PlayerState::kIdle) {
            LVA_LOGI(kTag, "sendspin stream: stopping mpv music");
            player_->Stop();
        }
    }
    if (processor_ != nullptr) {
        processor_->SetExternalFarEndActive(active);
    }
    lva::audio::MicroWakeWord::SetFarEndTelemetry(active);
    const auto music_state = player_ != nullptr
        ? player_->State()
        : lva::audio::PlayerState::kIdle;
    OnPlayerStateChanged(music_state);
}

void MediaPlayerEntity::OnSendspinMuteRequest(bool muted) {
    if (muted == state_.preferences.media_muted) return;
    ApplyMute(muted);
    BroadcastState();
}

void MediaPlayerEntity::ApplyMute(bool mute) {
    if (state_.preferences.media_muted == mute) return;
    state_.PersistMediaMuted(mute);
    if (sendspin_ != nullptr) sendspin_->SetMuted(mute);
}

void MediaPlayerEntity::PlaySendspinUri(const std::string& uri) {
    if (sendspin_ == nullptr) {
        LVA_LOGW(kTag, "PLAY_MEDIA %s: Sendspin disabled", uri.c_str());
        return;
    }
    const std::string target = uri.substr(std::strlen(kSendspinUriPrefix));
    if (target.empty()) {
        LVA_LOGW(kTag, "PLAY_MEDIA: invalid URI '%s'", uri.c_str());
        return;
    }
    if (player_ != nullptr &&
        player_->State() != lva::audio::PlayerState::kIdle) {
        player_->Stop();
    }
    last_source_ = Source::kSendspin;  // also covers the wait for the first stream
    if (target == "current") {
        sendspin_->Play();
    } else {
        sendspin_->ConnectTo("ws://" + target);
    }
}

void MediaPlayerEntity::BroadcastState() {
    if (!state_.broadcast) return;

    ::MediaPlayerStateResponse resp;
    resp.set_key(key());
    switch (play_state_) {
        case PlayState::kIdle:
            resp.set_state(::MEDIA_PLAYER_STATE_IDLE);
            break;
        case PlayState::kPlaying:
            resp.set_state(::MEDIA_PLAYER_STATE_PLAYING);
            break;
        case PlayState::kPaused:
            resp.set_state(::MEDIA_PLAYER_STATE_PAUSED);
            break;
    }
    resp.set_volume(static_cast<float>(
        state_.volume.load(std::memory_order_relaxed)));
    resp.set_muted(state_.preferences.media_muted);
    state_.broadcast(lva::proto::kIdMediaPlayerStateResponse, resp);
    LVA_LOGD(kTag, "broadcast state -> %d", static_cast<int>(play_state_));
}

void MediaPlayerEntity::OnListEntities(const ResponseSink& sink) {
    ::ListEntitiesMediaPlayerResponse resp;
    resp.set_object_id(object_id());
    resp.set_key(key());
    resp.set_name(name());
    resp.set_supports_pause(true);
    resp.set_feature_flags(kFeatureFlags);
    sink(lva::proto::kIdListEntitiesMediaPlayerResponse, resp);
}

void MediaPlayerEntity::EmitState(const ResponseSink& sink) const {
    ::MediaPlayerStateResponse resp;
    resp.set_key(key());
    switch (play_state_) {
        case PlayState::kIdle:
            resp.set_state(::MEDIA_PLAYER_STATE_IDLE);
            break;
        case PlayState::kPlaying:
            resp.set_state(::MEDIA_PLAYER_STATE_PLAYING);
            break;
        case PlayState::kPaused:
            resp.set_state(::MEDIA_PLAYER_STATE_PAUSED);
            break;
    }
    resp.set_volume(static_cast<float>(
        state_.volume.load(std::memory_order_relaxed)));
    resp.set_muted(state_.preferences.media_muted);
    sink(lva::proto::kIdMediaPlayerStateResponse, resp);
}

void MediaPlayerEntity::OnSubscribeStates(const ResponseSink& sink) {
    EmitState(sink);
}

void MediaPlayerEntity::OnCommand(
    const ::google::protobuf::MessageLite& request,
    std::uint32_t request_msg_type_id,
    const ResponseSink& sink) {
    if (request_msg_type_id != lva::proto::kIdMediaPlayerCommandRequest) return;
    const auto& cmd = static_cast<const ::MediaPlayerCommandRequest&>(request);
    if (cmd.key() != key()) return;

    bool state_changed = false;

    if (cmd.has_command() && cmd.command() == ::MEDIA_PLAYER_COMMAND_MUTE) {
        ApplyMute(true);  // A combined mute + volume command must never raise the output.
    }
    if (cmd.has_volume()) {
        const double v = std::clamp(static_cast<double>(cmd.volume()),
                                    0.0, 1.0);
        LVA_LOGI(kTag, "command: volume -> %.3f", v);
        state_.PersistVolume(v);
        state_changed = true;
    }

    if (cmd.has_command()) {
        const auto command = cmd.command();
        switch (command) {
            case ::MEDIA_PLAYER_COMMAND_PLAY: {
                // Back to the last media source, like speaker_source's
                // fallback to last_source. With no paused mpv media to
                // resume, PLAY goes to the Sendspin group.
                auto* command_player = CommandPlayer();
                const bool mpv_paused =
                    player_ != nullptr &&
                    player_->State() == lva::audio::PlayerState::kPaused;
                if (command_player == player_ && sendspin_ != nullptr &&
                    (last_source_ == Source::kSendspin || !mpv_paused)) {
                    LVA_LOGI(kTag, "command: PLAY (sendspin group)");
                    sendspin_->Play();
                    break;  // state follows the stream
                }
                if (command_player == nullptr ||
                    command_player->State() !=
                        lva::audio::PlayerState::kPaused) {
                    LVA_LOGI(kTag, "command: PLAY ignored (nothing to resume)");
                    break;
                }
                LVA_LOGI(kTag, "command: PLAY (resume)");
                command_player->Resume();
                play_state_ = PlayState::kPlaying;
                state_changed = true;
                break;
            }
            case ::MEDIA_PLAYER_COMMAND_PAUSE: {
                if (SendspinIsCommandTarget()) {
                    // Group wide, as in ESPHome's sendspin media source.
                    LVA_LOGI(kTag, "command: PAUSE (sendspin group)");
                    sendspin_->Pause();
                    break;
                }
                LVA_LOGI(kTag, "command: PAUSE");
                auto* command_player = CommandPlayer();
                if (command_player != nullptr) command_player->Pause();
                play_state_ = PlayState::kPaused;
                state_changed = true;
                break;
            }
            case ::MEDIA_PLAYER_COMMAND_STOP: {
                if (SendspinIsCommandTarget()) {
                    // This speaker only: leave the group.
                    LVA_LOGI(kTag, "command: STOP (leave sendspin group)");
                    sendspin_->LeaveGroup();
                    break;
                }
                LVA_LOGI(kTag, "command: STOP");
                auto* command_player = CommandPlayer();
                if (command_player != nullptr) command_player->Stop();
                play_state_ = CurrentPlayState();
                state_changed = true;
                break;
            }
            case ::MEDIA_PLAYER_COMMAND_ENQUEUE: {
                // The native entity owns the local music playlist. Group
                // enqueues belong to the separate Music Assistant player.
                // A paused group or a newly selected group has no active PCM yet.
                const bool group_selected = sendspin_ &&
                    (SendspinActive() || last_source_ == Source::kSendspin ||
                     (last_source_ == Source::kNone && sendspin_->IsGroupPlaying()));
                if (!cmd.has_media_url() || cmd.media_url().empty() || cmd.announcement() ||
                    cmd.media_url().rfind(kSendspinUriPrefix, 0) == 0 || group_selected) {
                    LVA_LOGW(kTag, "enqueue is supported for the local music source");
                } else if (player_ == nullptr || !player_->Enqueue(cmd.media_url())) {
                    LVA_LOGW(kTag, "could not append music to the local playlist");
                }
                // Even a rejected append must not fall through to loadfile replace.
                EmitState(sink);
                return;
            }
            case ::MEDIA_PLAYER_COMMAND_MUTE:
                state_changed = true;
                break;
            case ::MEDIA_PLAYER_COMMAND_UNMUTE:
                ApplyMute(false);
                state_changed = true;
                break;
            default:
                LVA_LOGD(kTag, "command: ignoring unsupported subcommand %d",
                         static_cast<int>(command));
                break;
        }
    }

    if (cmd.has_media_url()) {
        const bool announcement =
            cmd.has_announcement() && cmd.announcement();
        LVA_LOGI(kTag, "command: PLAY_MEDIA url=%s announcement=%d",
                 cmd.media_url().c_str(), announcement ? 1 : 0);
        if (!announcement &&
            cmd.media_url().rfind(kSendspinUriPrefix, 0) == 0) {
            PlaySendspinUri(cmd.media_url());  // state follows the stream
        } else {
            if (!announcement && sendspin_ != nullptr) {
                // mpv takes the media pipeline: drop Sendspin audio and
                // leave the group (ESPHome stops the active source first).
                sendspin_->Deactivate();
            }
            lva::audio::IAudioPlayer* target =
                announcement && announce_player_ != nullptr
                    ? announce_player_
                    : player_;
            if (announcement && voice_.prepare_announcement) {
                voice_.prepare_announcement();
            }
            if (target == nullptr || !target->Play(cmd.media_url())) {
                LVA_LOGW(kTag, "PLAY_MEDIA could not start: %s", cmd.media_url().c_str());
            } else if (!announcement) {
                last_source_ = Source::kMpv;
            }
            play_state_ = CurrentPlayState();
            state_changed = true;
        }
    }

    if (state_changed) {
        EmitState(sink);
    }
}

}  // namespace lva::entities
