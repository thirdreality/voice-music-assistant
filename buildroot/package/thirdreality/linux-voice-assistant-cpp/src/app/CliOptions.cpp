#include "app/CliOptions.h"
#include "app/Defaults.h"
#include "audio/AfeConfig.h"

#include <getopt.h>
#include <arpa/inet.h>

#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string_view>

namespace lva::app {
namespace {
using audio::WakeCutoffs;
using Detector = WakeCutoffs::Detector;

struct CutoffOption {
    const char* name;
    Detector WakeCutoffs::*detector;
    std::optional<float> Detector::*field;
};

constexpr CutoffOption kCutoffOptions[] = {
    {"playback_wake_word_1_cutoff", &WakeCutoffs::wake_1, &Detector::playback},
    {"playback_wake_word_2_cutoff", &WakeCutoffs::wake_2, &Detector::playback},
    {"playback_stop_word_cutoff", &WakeCutoffs::stop, &Detector::playback},
    {"verified_wake_word_1_cutoff", &WakeCutoffs::wake_1, &Detector::verified},
    {"verified_wake_word_2_cutoff", &WakeCutoffs::wake_2, &Detector::verified},
    {"tts_wake_word_1_cutoff", &WakeCutoffs::wake_1, &Detector::tts},
    {"tts_wake_word_2_cutoff", &WakeCutoffs::wake_2, &Detector::tts},
    {"tts_stop_word_cutoff", &WakeCutoffs::stop, &Detector::tts},
    {"linear_playback_wake_word_1_cutoff", &WakeCutoffs::wake_1, &Detector::linear_playback},
    {"linear_playback_wake_word_2_cutoff", &WakeCutoffs::wake_2, &Detector::linear_playback},
    {"linear_playback_stop_word_cutoff", &WakeCutoffs::stop, &Detector::linear_playback},
    {"linear_tts_wake_word_1_cutoff", &WakeCutoffs::wake_1, &Detector::linear_tts},
    {"linear_tts_wake_word_2_cutoff", &WakeCutoffs::wake_2, &Detector::linear_tts},
    {"linear_tts_stop_word_cutoff", &WakeCutoffs::stop, &Detector::linear_tts},
};

bool ParseRange(const char* text, double minimum, double maximum, float& value) {
    char* end = nullptr;
    errno = 0;
    const double parsed = std::strtod(text, &end);
    if (errno == ERANGE || end == text || *end != '\0' || !std::isfinite(parsed) ||
        parsed < minimum || parsed > maximum) return false;
    value = static_cast<float>(parsed);
    return true;
}

bool ParseWakeCutoff(const char* arg, WakeCutoffs& cutoffs) {
    const std::string_view setting(arg);
    const auto equals = setting.find('=');
    if (equals == std::string_view::npos) return false;
    float value;
    if (!ParseRange(arg + equals + 1, 0.0, 1.0, value)) return false;
    for (const auto& option : kCutoffOptions) {
        if (setting.substr(0, equals) != option.name) continue;
        auto& field = (cutoffs.*option.detector).*option.field;
        if (value == 0) field.reset();
        else field = value;
        return true;
    }
    return false;
}

void PrintUsage(const char* argv0) {
    std::printf(
        "Usage: %s [options]\n"
        "\n"
        "Options:\n"
        "  --name <name>            Device name advertised to HA\n"
        "  --port <port>            TCP port to listen on (default: 6053)\n"
        "  --disable-wyoming        Disable shared STT and TTS servers and discovery\n"
        "  --wyoming-stt / --wyoming-tts  Limit sharing to selected engines (default: both)\n"
        "  --wyoming-stt-port <n>   Wyoming STT port (10301)\n"
        "  --wyoming-tts-port <n>   Wyoming TTS port (10201)\n"
        "  --wyoming-bind <IPv4>    Listen address (default: 0.0.0.0)\n"
        "  --wyoming-allow-host <IPv4>  Restrict to this host instead of the HA voice client\n"
        "  --wyoming-idle-unload <seconds>  Release idle models after 1-86400 s (120)\n"
        "  --enable-sendspin        Start Sendspin even if previously disabled in HA\n"
        "  --disable-sendspin       Disable Sendspin (default: on unless previously disabled)\n"
        "                           Last flag wins; neither flag changes saved settings.\n"
        "  --host <addr>            Bind address (default: 0.0.0.0)\n"
        "  --preferences-file <p>   JSON file for persisted prefs\n"
        "                           (default: /data/conf/sound.json)\n"
        "  --wakeword-type <type>   micro|open (default: micro); selects model directory\n"
        "  --wakeword-models <ids>  Comma-separated model IDs (default: okay_nabu)\n"
        "  --wake-cutoff <key=value>  Override a wake/stop threshold, 0-1 (0 = automatic)\n"
        "                           Repeat for multiple keys; last value per key wins.\n"
        "  --wake-pre-roll-ms <ms>  HA audio before wake detection, 0-2000\n"
        "                           (default: 400; longer includes the wake phrase)\n"
        "  --ha-audio-multiplier <n|auto>  HA input gain, 0.5-2.0 (default: 1.0)\n"
        "  --ha-auto-gain-limit <n>        Limit for auto gain, 1.0-2.0 (default: 1.5)\n"
        "  --audio-device <dev>     PulseAudio device name\n"
        "  --capture-backend <b>    Capture backend: alsa|pulse (default: alsa)\n"
        "                           alsa enables hardware-loopback AEC.\n"
        "  --capture-alsa-device    ALSA capture device for the alsa backend\n"
        "                           (default: hw:0,4)\n"
        "  --capture-mic-channel    0-based mic channel within the alsa\n"
        "                           stream (default: 0)\n"
        "  --capture-ref-channels   Comma-separated 0-based ref channels;\n"
        "                           empty/none disables AEC. (default: 2,3)\n"
        "  --capture-afe <mode>     auto|legacy|delay-sum|mvdr (default: auto on dual-mic ALSA)\n"
        "                           PulseAudio and alternate channel layouts default to legacy.\n"
        "  --afe-config <path>      Optional dual-mic JSON. Auto enables linear_wake with AEC.\n"
        "  --afe-test-capture-dir <new-dir>\n"
        "                           Save one ALSA QA take (raw, wake, speech, secondary PCM).\n"
        "  --afe-test-capture-seconds <n>\n"
        "                           QA take duration, 1-60 seconds (default: 60).\n"
        "  --continue-conversation-delay <s>\n"
        "                           Seconds to wait after TTS finishes before\n"
        "                           opening the mic for a continued\n"
        "                           conversation (default: 0.5)\n"
        "  --voice-backend <b>      ha|local. ha sends voice commands and answers\n"
        "                           to HA Assist (default). local runs STT and TTS\n"
        "                           on-device and sends text for intent handling.\n"
        "                           A saved voice_backend overrides this default.\n"
        "  --stt-model <path>       whisper.cpp ggml model for local STT\n"
        "                           (default: downloaded to /data/models/stt/\n"
        "                           ggml-tiny.en-q5_1.bin; a custom path is\n"
        "                           used as is and never downloaded)\n"
        "  --stt-model-url <url>    Download URL for the default STT model\n"
        "                           (testing a mirror; size and sha256 must\n"
        "                           still match)\n"
        "  --stt-threads <n>        Local STT decode threads, 1-4 (default: 4)\n"
        "  --tts-threads <n>        Local TTS decode threads, 1-4 (default: 2)\n"
        "  --tts-data-dir <dir>     espeak-ng-data directory\n"
        "                           (default: /usr/share/thirdreality/tts/espeak-ng-data)\n"
        "  --conversation-agent <id>\n"
        "                           HA conversation agent for the local\n"
        "                           backend (default: HA's default agent)\n"
        "  --stt-dump-wav <path>    Save the latest local-STT utterance to a WAV file\n"
        "  --stt-dump-dir <new-dir> Save each local-STT utterance as a separate WAV and log row\n"
        "  --debug                  Enable debug logging and write it to\n"
        "                           /usr/share/thirdreality/log/lva.log\n"
        "  --help                   Show this help and exit\n",
        argv0);
    std::printf("\nKeys for --wake-cutoff (example: --wake-cutoff playback_wake_word_1_cutoff=0.61):\n");
    for (const auto& option : kCutoffOptions) std::printf("  %s\n", option.name);
}

}  // namespace

bool ParseCli(int argc, char** argv, CliOptions& out) {
    enum { kAfeTestCaptureDir = 256, kAfeTestCaptureSeconds, kSttDumpDir,
           kHaAudioMultiplier, kHaAutoGainLimit, kWakeCutoff, kEnableSendspin, kDisableSendspin,
           kDisableWyoming, kShareStt, kShareTts, kSttPort, kTtsPort, kBind, kAllow, kUnload };
    static const struct option long_options[] = {
        {"name", required_argument, nullptr, 'n'},
        {"disable-wyoming", no_argument, nullptr, kDisableWyoming},
        {"wyoming-stt", no_argument, nullptr, kShareStt},
        {"wyoming-tts", no_argument, nullptr, kShareTts},
        {"wyoming-stt-port", required_argument, nullptr, kSttPort},
        {"wyoming-tts-port", required_argument, nullptr, kTtsPort},
        {"wyoming-bind", required_argument, nullptr, kBind},
        {"wyoming-allow-host", required_argument, nullptr, kAllow},
        {"wyoming-idle-unload", required_argument, nullptr, kUnload},
        {"enable-sendspin", no_argument, nullptr, kEnableSendspin},
        {"disable-sendspin", no_argument, nullptr, kDisableSendspin},
        {"port", required_argument, nullptr, 'p'},
        {"host", required_argument, nullptr, 'H'},
        {"preferences-file", required_argument, nullptr, 'f'},
        {"audio-device", required_argument, nullptr, 'a'},
        {"wakeword-type", required_argument, nullptr, 'w'},
        {"wakeword-models", required_argument, nullptr, 'm'},
        {"wake-cutoff", required_argument, nullptr, kWakeCutoff},
        {"wake-pre-roll-ms", required_argument, nullptr, 'P'},
        {"ha-audio-multiplier", required_argument, nullptr, kHaAudioMultiplier},
        {"ha-auto-gain-limit", required_argument, nullptr, kHaAutoGainLimit},
        {"capture-backend", required_argument, nullptr, 'B'},
        {"capture-alsa-device", required_argument, nullptr, 'A'},
        {"capture-mic-channel", required_argument, nullptr, 'M'},
        {"capture-ref-channels", required_argument, nullptr, 'R'},
        {"capture-afe", required_argument, nullptr, 'F'},
        {"afe-config", required_argument, nullptr, 'E'},
        {"afe-test-capture-dir", required_argument, nullptr, kAfeTestCaptureDir},
        {"afe-test-capture-seconds", required_argument, nullptr, kAfeTestCaptureSeconds},
        {"continue-conversation-delay", required_argument, nullptr, 'C'},
        {"voice-backend", required_argument, nullptr, 'V'},
        {"stt-model", required_argument, nullptr, 'S'},
        {"stt-model-url", required_argument, nullptr, 'U'},
        {"stt-threads", required_argument, nullptr, 'J'},
        {"tts-threads", required_argument, nullptr, 'K'},
        {"tts-data-dir", required_argument, nullptr, 'T'},
        {"conversation-agent", required_argument, nullptr, 'G'},
        {"stt-dump-wav", required_argument, nullptr, 'D'},
        {"stt-dump-dir", required_argument, nullptr, kSttDumpDir},
        {"debug", no_argument, nullptr, 'd'},
        {"help", no_argument, nullptr, 'h'},
        {nullptr, 0, nullptr, 0},
    };

    bool capture_seconds_set = false;
    bool explicit_afe = false;
    bool disable_wyoming = false;
    bool wyoming_port_set = false;
    int c;
    while ((c = ::getopt_long(argc, argv, "", long_options, nullptr)) != -1) {
        switch (c) {
            case kDisableWyoming: disable_wyoming = true; break;
            case kShareStt: out.wyoming.stt = true; break;
            case kShareTts: out.wyoming.tts = true; break;
            case kBind:
            case kAllow: {
                in_addr addr{};
                if (inet_pton(AF_INET, optarg, &addr) != 1 ||
                    (c == kAllow && addr.s_addr == INADDR_ANY)) return false;
                (c == kBind ? out.wyoming.bind : out.wyoming.allow_host) = optarg;
                break;
            }
            case kSttPort:
            case kTtsPort:
            case kUnload: {
                char* end = nullptr;
                const auto value = std::strtol(optarg, &end, 10);
                if (*end || value < 1 || value > (c == kUnload ? 86400 : 65535)) return false;
                if (c == kUnload) out.wyoming.idle_seconds = static_cast<int>(value);
                else {
                    wyoming_port_set = true;
                    auto& port = c == kSttPort ? out.wyoming.stt_port : out.wyoming.tts_port;
                    port = static_cast<std::uint16_t>(value);
                }
                break;
            }
            case kEnableSendspin:
            case kDisableSendspin:
                out.sendspin_enabled = c == kEnableSendspin;
                break;
            case 'n':
                out.device_name = optarg;
                break;
            case 'H':
                out.host = optarg;
                break;
            case 'd':
                out.debug = true;
                break;
            case 'f':
                out.preferences_file = optarg;
                break;
            case 'a':
                out.audio_device = optarg;
                break;
            case 'w':
                out.wakeword_type = optarg;
                break;
            case 'm':
                out.wakeword_models = optarg;
                break;
            case 'P': {
                char* end = nullptr;
                errno = 0;
                const long v = std::strtol(optarg, &end, 10);
                if (errno == ERANGE || end == optarg || *end != '\0' || v < 0 || v > 2000) {
                    std::fprintf(stderr, "Invalid --wake-pre-roll-ms: %s\n", optarg);
                    return false;
                }
                out.wake_pre_roll_ms = static_cast<int>(v);
                break;
            }
            case kWakeCutoff:
                if (!ParseWakeCutoff(optarg, out.wake_cutoffs)) {
                    std::fprintf(stderr, "Invalid --wake-cutoff: %s (see --help for keys and range)\n", optarg);
                    return false;
                }
                break;
            case kHaAudioMultiplier: {
                if (std::string_view(optarg) == "auto") {
                    out.ha_audio_gain.multiplier.reset();
                    break;
                }
                float gain;
                if (!ParseRange(optarg, 0.5, 2.0, gain)) {
                    std::fprintf(stderr, "Invalid --ha-audio-multiplier: %s\n", optarg);
                    return false;
                }
                out.ha_audio_gain.multiplier = gain;
                break;
            }
            case kHaAutoGainLimit:
                if (!ParseRange(optarg, 1.0, 2.0, out.ha_audio_gain.auto_limit)) {
                    std::fprintf(stderr, "Invalid --ha-auto-gain-limit: %s\n", optarg);
                    return false;
                }
                break;
            case 'B':
                out.capture_backend = optarg;
                break;
            case 'A':
                out.capture_alsa_device = optarg;
                break;
            case 'M': {
                char* end = nullptr;
                const long value = std::strtol(optarg, &end, 10);
                if (end == optarg || *end != '\0' || value < 0 || value > 3) {
                    std::fprintf(stderr, "Invalid --capture-mic-channel: %s\n", optarg);
                    return false;
                }
                out.capture_mic_channel = static_cast<int>(value);
                break;
            }
            case 'R':
                out.capture_ref_channels = optarg;
                break;
            case 'F':
                explicit_afe = true;
                out.capture_afe = optarg;
                if (out.capture_afe != "legacy" && !audio::ParseSpatialMode(out.capture_afe)) {
                    std::fprintf(stderr, "Invalid --capture-afe: %s\n", optarg);
                    return false;
                }
                break;
            case 'E':
                out.afe_config = optarg;
                break;
            case kAfeTestCaptureDir:
                out.afe_test_capture_dir = optarg;
                break;
            case kAfeTestCaptureSeconds: {
                char* end = nullptr;
                const long value = std::strtol(optarg, &end, 10);
                if (end == optarg || *end != '\0' || value < 1 || value > 60) {
                    std::fprintf(stderr, "Invalid --afe-test-capture-seconds: %s\n", optarg);
                    return false;
                }
                out.afe_test_capture_seconds = static_cast<unsigned>(value);
                capture_seconds_set = true;
                break;
            }
            case 'V':
                out.voice_backend = optarg;
                // Accept existing launch scripts without exposing a third mode.
                if (out.voice_backend == "local_ha_questions") out.voice_backend = "ha";
                if (!IsLocalBackend(out.voice_backend) && out.voice_backend != "ha") {
                    std::fprintf(stderr, "Invalid --voice-backend: %s\n", optarg);
                    return false;
                }
                break;
            case 'S':
                out.stt_model = optarg;
                break;
            case 'U':
                out.stt_model_url = optarg;
                break;
            case 'J': {
                char* end = nullptr;
                const long v = std::strtol(optarg, &end, 10);
                if (end == optarg || *end != '\0' || v < 1 || v > 4) {
                    std::fprintf(stderr, "Invalid --stt-threads: %s\n", optarg);
                    return false;
                }
                out.stt_threads = static_cast<int>(v);
                break;
            }
            case 'K': {
                char* end = nullptr;
                const long v = std::strtol(optarg, &end, 10);
                if (end == optarg || *end != '\0' || v < 1 || v > 4) {
                    std::fprintf(stderr, "Invalid --tts-threads: %s\n", optarg);
                    return false;
                }
                out.tts_threads = static_cast<int>(v);
                break;
            }
            case 'T':
                out.tts_data_dir = optarg;
                break;
            case 'G':
                out.conversation_agent = optarg;
                break;
            case 'D':
                out.stt_dump_wav = optarg;
                break;
            case kSttDumpDir:
                out.stt_dump_dir = optarg;
                break;
            case 'C': {
                char* end = nullptr;
                const double v = std::strtod(optarg, &end);
                if (end == optarg || v < 0.0) {
                    std::fprintf(stderr, "Invalid --continue-conversation-delay: %s\n", optarg);
                    return false;
                }
                out.continue_conversation_delay = v;
                break;
            }
            case 'p': {
                char* end = nullptr;
                errno = 0;
                const long v = std::strtol(optarg, &end, 10);
                if (errno == ERANGE || end == optarg || *end != '\0' || v <= 0 || v > 65535) {
                    std::fprintf(stderr, "Invalid --port: %s\n", optarg);
                    return false;
                }
                out.port = static_cast<std::uint16_t>(v);
                break;
            }
            case 'h':
                PrintUsage(argv[0]);
                std::exit(0);
            case '?':
            default:
                PrintUsage(argv[0]);
                return false;
        }
    }
    // Explicit Wyoming settings must not conflict with the ESPHome API.
    if ((wyoming_port_set || out.wyoming.stt || out.wyoming.tts) &&
        (out.wyoming.stt_port == out.wyoming.tts_port ||
         out.wyoming.stt_port == out.port || out.wyoming.tts_port == out.port)) {
        std::fputs("Wyoming and API ports must be distinct\n", stderr);
        return false;
    }
    if (disable_wyoming) {
        out.wyoming.stt = out.wyoming.tts = false;
    } else if (!out.wyoming.stt && !out.wyoming.tts) {
        // On upgrade a custom ESPHome port takes precedence over a shared service.
        out.wyoming.stt = out.wyoming.stt_port != out.port;
        out.wyoming.tts = out.wyoming.tts_port != out.port;
    }
    // Older launchers could select PulseAudio or repurpose mic 0/1 as
    // loopback without an AFE flag. Resolve the default after all arguments.
    if (!explicit_afe && (out.capture_backend == "pulse" || out.capture_mic_channel > 1 ||
                          out.capture_ref_channels.find_first_of("01") != std::string::npos)) {
        out.capture_afe = "legacy";
    }
    if (out.capture_afe != "legacy" && out.capture_backend != "alsa") {
        std::fputs("Dual-mic AFE requires --capture-backend alsa\n", stderr);
        return false;
    }
    if (out.capture_afe == "legacy" && !out.afe_config.empty()) {
        std::fputs("--afe-config requires --capture-afe delay-sum, mvdr or auto\n", stderr);
        return false;
    }
    if (capture_seconds_set && out.afe_test_capture_dir.empty()) {
        std::fputs("--afe-test-capture-seconds requires --afe-test-capture-dir\n", stderr);
        return false;
    }
    if (!out.afe_test_capture_dir.empty() && out.capture_backend != "alsa") {
        std::fputs("--afe-test-capture-dir requires --capture-backend alsa\n", stderr);
        return false;
    }
    if (!out.stt_dump_dir.empty() && !out.stt_dump_wav.empty()) {
        std::fputs("Choose one of --stt-dump-dir and --stt-dump-wav\n", stderr);
        return false;
    }
    return true;
}

}  // namespace lva::app
