
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace lva::state {

class Preferences {
   public:
    enum class Format {
        kPreferences,  // legacy plain JSON; volume normalized 0..1
        kSound,        // /data/conf/sound.json; volume 0..100; extra keys
    };

    std::vector<std::optional<std::string>> active_wake_words;

    // Present (even when empty) after an explicit selection or legacy migration.
    std::optional<std::vector<std::string>> active_wake_types;

    std::optional<double> volume;
    bool media_muted = false;

    // 0 = disabled, 1 = enabled. Anything outside is treated as 0.
    int thinking_sound = 0;
    bool wake_sound = true;

    inline static const std::vector<std::string> kWakeProfiles{
        "Slightly sensitive", "Moderately sensitive", "Very sensitive", "Custom"};
    std::string wake_sensitivity_profile = kWakeProfiles.front();
    // Keep the last manual settings when temporarily trying a preset.
    std::optional<double> custom_wake_1;
    std::optional<double> custom_wake_2;

    // Seconds; nullopt = CLI default.
    std::optional<double> continue_conversation_delay;

    std::optional<double> wake_word_1_sensitivity;
    std::optional<double> wake_word_2_sensitivity;
    std::optional<double> stop_word_sensitivity;

    std::optional<double> playback_wake_word_1_cutoff;
    std::optional<double> playback_wake_word_2_cutoff;
    std::optional<double> playback_stop_word_cutoff;

    std::optional<double> verified_wake_word_1_cutoff;
    std::optional<double> verified_wake_word_2_cutoff;

    std::optional<double> tts_wake_word_1_cutoff;
    std::optional<double> tts_wake_word_2_cutoff;
    std::optional<double> tts_stop_word_cutoff;
    std::optional<double> linear_playback_wake_word_1_cutoff;
    std::optional<double> linear_playback_wake_word_2_cutoff;
    std::optional<double> linear_playback_stop_word_cutoff;
    std::optional<double> linear_tts_wake_word_1_cutoff;
    std::optional<double> linear_tts_wake_word_2_cutoff;
    std::optional<double> linear_tts_stop_word_cutoff;

    // HA applies one multiplier to the channel selected for this turn.
    std::string ha_audio_gain_mode = "Standard";
    double ha_audio_multiplier = 1.0;
    double ha_auto_gain_limit = 1.5;
    std::optional<int> ha_command_pre_roll_ms;

    int speech_boost_db = 0;  // 0..12, processed speech only

    // WebRTC noise suppression, 0 = off, 1..4 = suppression strength.
    int mic_noise_suppression = 2;

    // "ha" or "local"; nullopt = CLI default.
    std::optional<std::string> voice_backend;

    // Local TTS speed in words per minute; nullopt = built-in default.
    std::optional<int>         tts_rate;

    // In-process Sendspin player (Music Assistant).
    bool sendspin_enabled = true;

    // sound.json microphone switch.
    // Absent or invalid values carry no instruction for the running device.
    std::optional<int> mic_mute;  // 0 = muted, 1 = unmuted (GPIO 438)

    Format format() const noexcept { return format_; }
    bool mic_noise_default_applied() const noexcept { return mic_noise_default_applied_; }
    bool voice_backend_migrated() const noexcept { return voice_backend_migrated_; }
    bool is_mic_muted() const noexcept { return mic_mute.value_or(format_ == Format::kSound ? 0 : 1) == 0; }
    void set_mic_muted(bool muted) noexcept { mic_mute = muted ? 0 : 1; }

    bool SelectWakeProfile(const std::string& profile);

    static Preferences ForPath(const std::filesystem::path& storage_path);

    static Preferences LoadFromFile(const std::filesystem::path& storage_path,
                                    bool* loaded = nullptr, bool* corrupt = nullptr);
    // Shared by the reader and writer: one periodic warning per path/30 s.
    static bool ShouldLogWarning(const std::filesystem::path& storage_path);

    bool SaveToFile(const std::filesystem::path& storage_path) const;
    // Empty keys means no changes. Merge only selected fields into the latest
    // on-disk JSON, preserving changes made by external tools to other fields.
    bool SaveFields(const std::filesystem::path& storage_path,
                    const std::set<std::string>& keys, bool recover_corrupt = false,
                    const std::set<std::string>& startup_defaults = {}) const;
    std::set<std::string> ChangedFields(const Preferences& previous) const;

   private:
    bool Save(const std::filesystem::path& storage_path,
              const std::set<std::string>* keys, bool recover_corrupt,
              const std::set<std::string>& startup_defaults) const;
    Format format_ = Format::kPreferences;
    // Load metadata only; not persisted or included in ChangedFields().
    bool mic_noise_default_applied_ = true;
    bool voice_backend_migrated_ = false;
    std::string raw_data_text_;
};

// Keep the JSON keys, HA object IDs and persistence tracking in sync.
struct WakeCutoffSetting {
    const char* key;
    const char* name;
    std::optional<double> Preferences::*field;
    bool advanced = false;
};

inline constexpr WakeCutoffSetting kWakeCutoffs[] = {
    {"playback_wake_word_1_cutoff", "Playback Wake Word 1 Cutoff",
     &Preferences::playback_wake_word_1_cutoff},
    {"playback_wake_word_2_cutoff", "Playback Wake Word 2 Cutoff",
     &Preferences::playback_wake_word_2_cutoff},
    {"playback_stop_word_cutoff", "Playback Stop Word Cutoff",
     &Preferences::playback_stop_word_cutoff},
    {"verified_wake_word_1_cutoff", "Verified Wake Word 1 Cutoff",
     &Preferences::verified_wake_word_1_cutoff},
    {"verified_wake_word_2_cutoff", "Verified Wake Word 2 Cutoff",
     &Preferences::verified_wake_word_2_cutoff},
    {"tts_wake_word_1_cutoff", "TTS Wake Word 1 Cutoff",
     &Preferences::tts_wake_word_1_cutoff, true},
    {"tts_wake_word_2_cutoff", "TTS Wake Word 2 Cutoff",
     &Preferences::tts_wake_word_2_cutoff, true},
    {"tts_stop_word_cutoff", "TTS Stop Word Cutoff",
     &Preferences::tts_stop_word_cutoff, true},
    {"linear_playback_wake_word_1_cutoff", "Linear Playback Wake Word 1 Cutoff",
     &Preferences::linear_playback_wake_word_1_cutoff, true},
    {"linear_playback_wake_word_2_cutoff", "Linear Playback Wake Word 2 Cutoff",
     &Preferences::linear_playback_wake_word_2_cutoff, true},
    {"linear_playback_stop_word_cutoff", "Linear Playback Stop Word Cutoff",
     &Preferences::linear_playback_stop_word_cutoff, true},
    {"linear_tts_wake_word_1_cutoff", "Linear TTS Wake Word 1 Cutoff",
     &Preferences::linear_tts_wake_word_1_cutoff, true},
    {"linear_tts_wake_word_2_cutoff", "Linear TTS Wake Word 2 Cutoff",
     &Preferences::linear_tts_wake_word_2_cutoff, true},
    {"linear_tts_stop_word_cutoff", "Linear TTS Stop Word Cutoff",
     &Preferences::linear_tts_stop_word_cutoff, true},
};

}  // namespace lva::state
