
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace lva::tr {

enum class LedState {
    Idle,        // pipeline finished
    Listening,   // wake fired; mic streaming to HA
    Thinking,    // STT done, waiting on intent / TTS
    Speaking,    // TTS playing
    Error,       // pipeline error
    Muted,       // mic muted
    Unmuted,     // mic unmuted
};

void Show(LedState state);
// Use the ring for a timer until the latest voice phase can be shown again.
void ShowTimerRinging(bool ringing);
// True while a voice phase or timer uses the ring; the music lights hold back.
bool VoiceLightActive();
// Advances when an active voice light ends, even between music light ticks.
std::uint32_t VoiceLightReleaseCount();
void ShowAnimations(bool to_idle, const std::vector<std::string>& paths);

// Brief volume feedback, coalesced/throttled on the background worker.
void ShowVolumeChanged();

}  // namespace lva::tr
