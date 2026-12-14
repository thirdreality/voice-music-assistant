#pragma once

namespace lva::audio {

// Publish both limits atomically. A detector may finish processing a chunk
// after HA changes its subscription or the speaker starts playing.
struct WakeThreshold {
    float cutoff;
    float ordinary;
};

}  // namespace lva::audio
