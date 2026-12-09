#include "tr/LedRing.h"

#include <atomic>
#include <string>
#include <utility>

#include "tr/DeviceEffects.h"
#include "util/Log.h"

namespace lva::tr {

namespace {

constexpr const char* kTag    = "led";
constexpr const char* kAnimDir = "/usr/share/thirdreality/animation/";
std::atomic<bool> g_voice_light{false};
std::atomic<std::uint32_t> g_voice_light_releases{0};

// Voice and timer transitions run on the main loop.
LedState voice_state = LedState::Idle;
bool timer_ringing = false;

const char* AnimationFor(LedState s) {
    switch (s) {
        case LedState::Listening: return "active-waking.animation";
        case LedState::Thinking:  return "active-thinking.animation";
        case LedState::Speaking:  return "active-talking.animation";
        case LedState::Idle:      return "active-ending.animation";
        case LedState::Error:     return "active-ending.animation";
        case LedState::Muted:     return "mics-off_on.animation";
        case LedState::Unmuted:   return "none.animation";
    }
    return nullptr;
}

bool IsTerminal(LedState s) {
    switch (s) {
        case LedState::Idle:
        case LedState::Error:
        case LedState::Muted:
        case LedState::Unmuted:
            return true;
        default:
            return false;
    }
}

void QueueState(LedState state) {
    const char* anim_name = AnimationFor(state);
    if (anim_name == nullptr) {
        LVA_LOGW(kTag, "unknown LED state");
        return;
    }
    const bool to_idle = IsTerminal(state);
    if (!to_idle) g_voice_light.store(true, std::memory_order_relaxed);
    QueueLedAnimation(to_idle, std::string("array:string:") + kAnimDir + anim_name);

    // Mute feedback can occur during TTS. Release the voice light only once
    // the turn's terminal animation is queued.
    if ((state == LedState::Idle || state == LedState::Error) &&
        g_voice_light.exchange(false, std::memory_order_relaxed)) {
        g_voice_light_releases.fetch_add(1, std::memory_order_release);
    }
}

}  // namespace

void ShowAnimations(bool to_idle, const std::vector<std::string>& paths) {
    std::string array_arg = "array:string:";
    for (std::size_t i = 0; i < paths.size(); ++i) {
        if (i != 0) array_arg += ',';
        array_arg += paths[i];
    }
    // Sendspin rewrites dynamic animation files in place; identical paths do
    // not imply identical contents, so only coalesce pending requests here.
    QueueLedAnimation(to_idle, std::move(array_arg), false, false);
}

bool VoiceLightActive() { return g_voice_light.load(std::memory_order_relaxed); }

std::uint32_t VoiceLightReleaseCount() {
    return g_voice_light_releases.load(std::memory_order_acquire);
}

void Show(LedState state) {
    if (state != LedState::Muted && state != LedState::Unmuted) {
        voice_state = state;
        if (timer_ringing) return;
    }
    QueueState(state);
}

void ShowTimerRinging(bool ringing) {
    if (timer_ringing == ringing) return;
    timer_ringing = ringing;
    QueueState(ringing ? LedState::Speaking : voice_state);
}

void ShowVolumeChanged() {
    QueueLedAnimation(false, std::string("array:string:") + kAnimDir +
                             "volume-changed.animation", true);
}

}  // namespace lva::tr
