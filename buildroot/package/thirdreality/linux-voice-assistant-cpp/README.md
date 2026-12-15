# linux-voice-assistant-cpp

C++ rewrite of [OHF-Voice/linux-voice-assistant](https://github.com/OHF-Voice/linux-voice-assistant.git),
a Python-based voice satellite for Home Assistant. This project is a
full native replacement targeting embedded Linux (Amlogic A113X,
aarch64, Buildroot).

## Features

- ESPHome native API 1.15 server (TCP 6053, plain-text framing, protobuf)
  with voice capability discovery and mDNS (`_esphomelib._tcp`)
- Voice satellite: wake word -> STT -> intent -> TTS, timers, continued
  conversation. STT/TTS run in HA by default or on the device (see
  "Local voice backend")
- MicroWakeWord and OpenWakeWord (TFLite C runtime, dlopen)
- Automatic microphone gain and peak limiting for wake words and speech.
  STT Speech Boost adds 0–12 dB (default 0) to detected speech on the
  processed channel outside playback. Wake detection and the raw microphone
  channel are unchanged. Select device processing to use this adjustment.
  WebRTC noise suppression and ALSA echo cancellation with hardware loopback.
  PulseAudio capture is available as a fallback.
- One HA media player for mpv (HA media, TTS, announcements) and
  Sendspin (Music Assistant), see "Sendspin"
- ThirdReality hardware: LED ring (D-Bus), mic mute GPIO, system volume
  (`tr-volume`), tap/home gestures forwarded by `tr-buttond` over
  `/tmp/lva-control.sock`
- `sound.json` watcher (500 ms poll) for volume and mic mute changes made
  by other tools; other settings are applied through HA or on restart
- Supervisor HTTP API on port 8086 (MD5-signed commands), OTA
  (version check, download, MD5 verify, swupdate)
- Timezone sync from HA

### HA entities

On first discovery, HA leaves the **Thinking Sound** and **Sendspin**
switches disabled. The thinking tone defaults to off and the Sendspin
client defaults to running. Enable either switch on the device page to
change its setting. **Wake Sound** remains available by default.

To adjust individual
thresholds, noise suppression, speech boost, gain, pre-roll, conversation
delay or local speech rate, open the device's disabled entities and enable
the settings you need. Existing entity IDs and enabled settings are retained
when updating the firmware.

| Entity | object_id |
|---|---|
| Media Player | `linux_voice_assistant_media_player` |
| Mute (microphone input) | `mute` |
| Wake Sound | `wake_sound` |
| Wake Word Sensitivity | `wake_word_sensitivity` |
| Thinking Sound | `thinking_sound` |
| Wake Word 1 / 2 Sensitivity | `wake_word_1_sensitivity`, `wake_word_2_sensitivity` |
| Playback Wake Word 1 / 2 Cutoff | `playback_wake_word_1_cutoff`, `playback_wake_word_2_cutoff` |
| Playback Stop Word Cutoff | `playback_stop_word_cutoff` |
| Verified Wake Word 1 / 2 Cutoff | `verified_wake_word_1_cutoff`, `verified_wake_word_2_cutoff` |
| TTS Wake Word 1 Cutoff | `tts_wake_word_1_cutoff` |
| TTS Wake Word 2 Cutoff | `tts_wake_word_2_cutoff` |
| TTS Stop Word Cutoff | `tts_stop_word_cutoff` |
| Linear Playback Wake Word 1 Cutoff | `linear_playback_wake_word_1_cutoff` |
| Linear Playback Wake Word 2 Cutoff | `linear_playback_wake_word_2_cutoff` |
| Linear Playback Stop Word Cutoff | `linear_playback_stop_word_cutoff` |
| Linear TTS Wake Word 1 Cutoff | `linear_tts_wake_word_1_cutoff` |
| Linear TTS Wake Word 2 Cutoff | `linear_tts_wake_word_2_cutoff` |
| Linear TTS Stop Word Cutoff | `linear_tts_stop_word_cutoff` |
| Stop Word Sensitivity | `stop_word_sensitivity` |
| Continue Conversation Delay | `continue_conversation_delay` |
| Mic Noise Suppression | `mic_noise` |
| STT Speech Boost (dB) | `speech_boost_db` |
| Mic Auto Gain | `ha_audio_gain_mode` |
| HA Audio Multiplier | `ha_audio_multiplier` |
| HA Auto Gain Limit | `ha_auto_gain_limit` |
| HA Command Pre-roll (ms) | `ha_command_pre_roll_ms` |
| Speech Processing | `speech_processing` |
| Speech Rate (Local TTS) | `speech_rate` |
| Sendspin | `sendspin` |
| Home Button (event) | `thirdreality_home_button` |
| Firmware Update | `thirdreality_firmware_update` |
| Allow Background Internet Access | `allow_background_internet` |

The Mute switch disables microphone input and wake-word detection. Music,
announcements, TTS and timer sounds continue playing while the microphone
is muted. Mute feedback tones play only when speaker playback is idle.

### Wake settings

**Wake Sound** defaults to on. Turn it off to listen without a chime.
**Thinking Sound** is independent.

**Wake Word Sensitivity** applies to both slots. The three presets follow
[Home Assistant Voice PE](https://github.com/esphome/home-assistant-voice-pe/blob/26.9.0/home-assistant-voice.yaml#L1782-L1816).
New installations start at **Slightly sensitive**. Higher sensitivity lowers
the required match score and can increase false wakes.

| Packaged microWakeWord model | Slightly sensitive | Moderately sensitive | Very sensitive |
|---|---|---|---|
| Okay Nabu | 0.85 | 0.69 | 0.56 |
| Hey Jarvis | 0.97 | 0.92 | 0.83 |
| Hey Mycroft | 0.99 | 0.95 | 0.93 |

Changing a model in preset mode loads its own thresholds. OpenWakeWord and
microWakeWord models without a `micro.sensitivity_cutoffs` array (including
Alexa) use their manifest cutoff at all three levels. To tune these models,
enable **Wake Word 1 Sensitivity** or **Wake Word 2 Sensitivity**.

Previously saved numeric settings start in **Custom**. Writing either
numeric entity selects **Custom** and keeps the other slot's current value.
Returning to **Custom** after trying presets restores the saved manual
values by slot. Stop detection and explicit playback, TTS and verification
cutoffs remain independent.

### HA speech gain and diagnostics

**Mic Auto Gain** sets the multiplier sent with each HA listening request.
Local recognition, wake detection and speaker volume retain their own settings.
Changes apply to the next request, including a continued conversation.

| Mode | Behavior |
|---|---|
| Standard (default) | Send 1.0 to preserve the microphone signal. |
| Manual | Use **HA Audio Multiplier**, from 0.5 to 2.0. Higher settings can clip loud speech. |
| Auto | Estimate a multiplier from the buffered audio, up to **HA Auto Gain Limit** (1.0 to 2.0, default 1.5). |

Auto checks the enhanced signal for varying speech levels and limits the
increase using peaks on both channels. It falls back to 1.0 for steady noise,
little or no buffered speech, or an active **STT Speech Boost** setting.
An immediate follow-up often has no buffered speech. During speaker playback
all modes use 1.0. The factor stays fixed throughout a request, so a louder
command can still clip. Start with **Standard** and change one control at a time.

Optional diagnostic sensors are disabled by default in HA. Enable them on
the device's entity page. Peak readings show the largest absolute PCM sample
queued per channel as a percentage of full scale, before HA applies the gain.
A missing channel has no reading. The device cannot tell which channel HA used.

| Sensors | Measurement |
|---|---|
| HA Applied Gain, HA Enhanced Audio Peak, HA Raw Audio Peak | Values for the latest HA listening turn |
| Wake to First Audio | Time from local detection to queuing the first audio packet |
| End of Speech to Transcript | Time between HA VAD end and STT end events, when available |
| HA Wake Checks Accepted / Rejected, HA Wake Check Errors | Verification outcomes, including errors and timeouts |
| Mic Upload Ring Dropped Frames | Audio frames lost to a full upload buffer since capture started |
| Sendspin Disconnects, Sendspin Output Stalls | Lost sessions and periods of repeated output timeouts |

The counters are local to the running service. Muting the microphone or
disconnecting HA clears the per-turn readings. No recording is saved by
these sensors.

### Background internet access

**Allow Background Internet Access** defaults to **on** and is saved in
`/data/conf/network.json` across reboots and OTA. Turning it off stops
automatic firmware checks, public NTP fallback and automatic speech-model
downloads. Local HA, DHCP NTP and cached models remain usable; Wi-Fi status
requires only association and a local IP. Connectivity probes and offline
LED effects have been removed. Voice starts after Wi-Fi has a local IP and
the initial NTP attempt finishes. If NTP is unavailable, HA can set the clock
and refresh it hourly; an NTP-synchronized clock takes priority.

Explicit firmware checks/installs, speech-model downloads and requested
media playback may still access the internet. If an automatic speech-model
download is blocked or cancelled, local speech remains unavailable until the model is installed.
Select **3R Speaker** again to retry. Re-enabling the switch does not resume it.

This controls application requests over IPv4/IPv6, not firewall rules.
DHCP servers and services configured in HA remain under administrator control.
Firmware checks send the device model, version and MAC address to the OTA
service; default speech models come from GitHub release assets.

## Build

```
./go --docker trspk rebuild linux-voice-assistant-cpp
```

Full image:
```
./go --docker trspk <version>
```

sendspin-cpp is linked statically. After changing the `sendspin-cpp`
package, rebuild it and then this package; Buildroot does not rebuild
dependents on its own.

## Wake-to-stream audio

The Home Assistant speech backend sends two synchronized 16 kHz, 16-bit mono
PCM streams over the ESPHome API. `VoiceAssistantAudio.data` carries processed
speech, and `data2` carries the selected microphone before software processing.
HA 2026.12 can select the stream according to its speech-to-text provider's
audio processing preferences.

While connected and unmuted, the satellite keeps the last two seconds of audio
from both streams. The consumer trims older frames every 50 ms. The queue has
four seconds of nominal capacity (65,536 paired frames / 256 KiB after rounding)
to leave capture headroom between ticks. Capture never overwrites unread frames.

A detection carries the capture position of the last PCM frame consumed by
the wake detector. A verified wake uses that position for its pre-roll
boundary so frames captured during inference remain part of the command.
For ordinary Assist, streaming starts before the wake chime. Set **HA Command
Pre-roll (ms)** to include 0 to 2000 ms of audio before detection. Until
configured in HA, this follows `--wake-pre-roll-ms` (default 400 ms). Try
600 ms if you speak immediately after the wake word. Longer settings send
more room audio and may include the wake word in the transcript. This
setting leaves the verified wake boundary unchanged.
Audio captured after detection is kept even with a zero
lead-in. HA treats this lead-in as part of the command. Hardware-loopback AEC
on the default ALSA backend processes speaker output while the chime plays.

For supported wake words, enable **Next-generation voice** under **Settings →
System → Labs** in Home Assistant. For a fresh wake with verification enabled
and no speaker playback, the satellite sends up to 1.5 seconds of audio before
detection and reports the actual prefix length for each stream. HA verifies the
wake word and can trim it before recognition, allowing the wake word and command
to be spoken in one sentence. The satellite shows its listening state after
acceptance, and rejected detections end quietly.

During speaker playback, a wake that would normally be verified uses the short
command lead-in and starts listening immediately. Both the verification and
playback bypass paths omit the wake chime.

Each Cutoff setting defaults to 0 (automatic), which preserves the slot
sensitivity and the calibrated linear echo cancellation threshold. Higher
nonzero values require a stronger match. Playback settings apply to music and
Sendspin. TTS settings take priority during foreground speech and announcements,
including when music is ducked. Stop and the two wake slots are independent.

Enable the optional TTS, Linear Playback and Linear TTS entities in Home
Assistant to tune each detector. Linear settings affect the linear AEC path
for microWakeWord only. The first nonzero setting in each row wins.

| Detector | Music | Speech and announcements |
|---|---|---|
| Primary | Playback | TTS → Playback |
| Linear AEC | Linear Playback → Playback | Linear TTS → TTS → Linear Playback → Playback |

Verified overrides apply to the primary detector when HA requests a wake
prefix on a fresh idle turn. HA requests verification per connection, so use
automatic for a slot whose wake word is unsupported by your HA pipeline.

Mute and disconnect clear retained history. Continued conversation starts with
fresh audio after its configured settle delay. The separate on-device STT
backend retains its existing chime-before-listening behavior.

## Runtime invocation

Launched by `S99ha-speaker`:
```
/usr/bin/linux-voice-assistant-cpp \
    --name "$spk_name" \
    --port 6053
```

All options:
```
--name <name>              Device name (from device.json)
--port <port>              TCP port (default: 6053)
--host <addr>              Bind address (default: 0.0.0.0)
--preferences-file <p>     Prefs file (default: /data/conf/sound.json)
--audio-device <dev>       PulseAudio device (default: system default)
--wakeword-type <type>     "micro" or "open" (default: micro)
--wakeword-models <ids>    Comma-separated model IDs (default: okay_nabu)
--wake-pre-roll-ms <ms>    HA audio before detection, 0-2000 (default: 400)
--capture-backend <b>      Capture backend: alsa|pulse (default: alsa)
--capture-alsa-device <d>  ALSA capture device (default: hw:0,4)
--capture-mic-channel <n>  0-based mic channel in ALSA stream (default: 0)
--capture-ref-channels <c> Comma-separated 0-based ref channels for AEC;
                           empty or "none" disables AEC (default: 2,3)
--continue-conversation-delay <s>
                           Seconds to wait after TTS finishes before opening
                           the mic for a continued conversation (default: 0.5)
--voice-backend <b>        ha|local (default: ha). ha = stream audio to the HA
                           Assist pipeline; local = on-device STT + TTS.
                           Default only. The Speech Processing select overrides it.
--stt-model <path>         whisper.cpp ggml model (default: downloaded to
                           /data/models/stt/ggml-tiny.en-q5_1.bin; a custom
                           path is used as is, never downloaded)
--stt-model-url <url>      Download URL for the default STT model (testing a
                           mirror; size and sha256 must still match)
--stt-threads <n>          STT decode threads, 1-4 (default: 4)
--tts-threads <n>          TTS decode threads, 1-4 (default: 2)
--tts-data-dir <dir>       espeak-ng-data directory (TTS phonemizer)
                           (default: /usr/share/thirdreality/tts/espeak-ng-data)
--conversation-agent <id>  HA conversation agent, e.g. conversation.home_assistant
                           (default: HA's default agent)
--stt-dump-wav <path>      Write each STT utterance to this WAV (diagnostics)
--debug                    Enable debug logging, also written to
                           /usr/share/thirdreality/log/lva.log (5 MiB cap)
--help                     Show help
```

The wake-word model directory is derived from `--wakeword-type`:
`/usr/share/thirdreality/wakewords/microwakeword/` or `.../openwakeword/`.

## Source layout

```
proto/                      Vendored api.proto + api_options.proto
                            (aioesphomeapi v46.34.0)
src/main.cpp                Process entry point and allocator setup
src/app/                    Application ownership/lifecycle, CLI options,
                            entity registration, audio/voice/wake setup,
                            Sendspin control, periodic ticks, button commands,
                            preference effects and signal handling
src/protocol/               ESPHome wire framing, epoll TCP server, mDNS
src/state/                  Preferences (sound.json), asynchronous persistence,
                            shared state and application-supplied callbacks
src/entities/               ESPHome entities with explicit runtime dependencies
src/audio/                  AudioCapture, LibMpvPlayer, PcmRingBuffer,
                            MicroFeatures, MicroWakeWord, OpenWakeWord,
                            OpenWakeWordFeatures, WakeWordScanner,
                            WakeWordEngine, TfliteRuntime,
                            WebRtcProcessor, IAudioPlayer
src/satellite/              Voice pipeline state machine, LocalStt/LocalTts workers,
                            conversation.process reply parser
src/sendspin/               SendspinHub: sendspin-cpp client, PulseAudio
                            sink, identity files, music LED
src/tr/                     ThirdReality integration (control socket, LED,
                            mic mute GPIO, volume, model download,
                            supervisor, OTA, timezone sync, sound.json
                            watcher, background volume/LED effects)
src/tools/                  Dev tools (micro_features_dump, tflite_inspect,
                            wake_word_dump, aec_loopback_test, stt_wav_test,
                            tts_wav_test, conversation_reply_test)
src/util/                   Logging, shared MD5 and file SHA-256 helpers
third_party/microfrontend/  TFLM microfrontend + kissfft sources
third_party/tflite_c/       Prebuilt libtensorflowlite_c.so (GLIBC <= 2.29)
third_party/whisper.cpp/    Prebuilt whisper.cpp + ggml static libs (A113X),
                            memory patch, model alignment script
third_party/espeak-ng/      Prebuilt eSpeak-NG static libs (A113X), used as
                            the TTS phonemizer
third_party/sanotts/        sanoTTS piperlite runtime (neural TTS), NEON
                            kernels, voice file converter
wakewords/microwakeword/    MicroWakeWord .tflite + .json models
wakewords/openwakeword/     OpenWakeWord .tflite + .json (+ mel/embedding)
sounds/                     UI feedback sounds (wake_word_triggered,
                            processing, timer_finished, mute_switch_on,
                            mute_switch_off)
```

## Dependencies (Buildroot)

host-protobuf, protobuf, json-for-modern-cpp, mpv, pulseaudio,
alsa-lib, webrtc-audio-processing, libcurl, avahi (daemon + libdns_sd
compatibility), tr-volume, sendspin-cpp (static, staging only).
Plus the vendored libtensorflowlite_c.so (dlopen'd at runtime, not
linked) and liblva_speech.so (built here, installed to /usr/lib).

## Sendspin

LVA runs the Sendspin player (sendspin-cpp) in process, following
ESPHome's sendspin hub + media_source + speaker_source design.

- The HA media player state follows the active source. A Sendspin stream
  reads PLAYING from stream start to stream end.
- PAUSE / PLAY go to the whole Sendspin group. STOP leaves the group
  (this speaker only). `play_media sendspin://current` resumes the group;
  `sendspin://host:port` connects to that server.
- mpv and Sendspin take the speaker from each other. Voice turns and HA
  announcements duck Sendspin (-12 dB).
- Volume and mute are synced both ways with the server.
- Tap: abort TTS, else pause / resume. Double tap: music LED on/off
  (`led_disabled` in `/data/conf/sendspin.json`, off by default).
- The "Sendspin" switch (`sendspin_enabled` in `sound.json`, default on)
  starts / stops the client. `_sendspin._tcp` (port 8928, TXT
  `path=/sendspin`) is published only while it runs. A failed start is
  retried every 5 s.
- Identity and pairing live in `/data/conf/sendspin-state/`; keep it to
  keep the Music Assistant player. The client sends the device MAC, so
  Music Assistant hides the duplicate HA media player.
- Requires Music Assistant 2.10.7+ or 2.11.0b4+ (Sendspin 1.0.0-rc1).

## Local voice backend

**Speech Processing** offers two choices.

- **Home Assistant** (default) sends ordinary voice commands and spoken
  answers to HA-initiated questions to the HA Assist pipeline.
- **3R Speaker** performs speech recognition and synthesis locally. HA
  handles intents from text. This mode does not send microphone audio to HA
  or accept HA-initiated spoken answers.

The selection is saved as `voice_backend` in `/data/conf/sound.json` and
overrides `--voice-backend ha|local`. Upgrading from the former hybrid
mode selects **Home Assistant**, including for ordinary voice commands.
Select **3R Speaker** to keep microphone audio on the device.

- The TTS voice (`amy`, 2.8 MB) and the espeak-ng phonemizer data ship
  in `/usr/share/thirdreality/tts`; see `models/README.md`. The STT
  model (31 MB) is downloaded to `/data/models/stt` from the `v1.2.4`
  GitHub release; see `models/README.md`. Startup downloads are requested
  only when local speech is selected and background internet access is
  allowed. Selecting `3R Speaker` explicitly can request a download even
  with background access off. Downloads resume after a drop, and the file
  is installed only after its sha256 matches.
- While a local model is missing or downloading, ordinary wake input waits for
  the model. A download failure leaves the selected processing mode in place.
  Select local processing again to retry, or select Home Assistant to process
  ordinary voice commands on HA.
- Switching backend restarts LVA (once the current voice turn ends);
  the init script's monitor starts it again within ~10 s.
- "Speech Rate (Local TTS)" (100-250 wpm, 165 = normal speed) applies
  to the next reply without a restart. It only affects the local
  backend; with `Home Assistant` the voice is set in the HA Assist
  pipeline.
- Local TTS initialization, speed updates, synthesis and WAV output run on
  one `lva-tts` worker. The main loop polls completed jobs and starts playback.
  A replacement keeps only the latest pending job; stop/mute/disconnect discard
  cancelled results. Cancellation is checked between model stages and decoder
  chunks, so it cannot interrupt an individual model call. Shutdown waits for
  the worker before releasing its engine and removes outstanding WAV files.
  The worker removes `/tmp/lva-tts` at startup to reclaim files left by crashes.
  Jobs time out after 60 s without progress; completed model stages and decoder
  chunks renew the deadline, allowing longer synthesis while it keeps advancing.
  Initialization and queue waits are also covered. A stalled announcement falls
  back to its HA media URL when available; otherwise the turn ends without
  continuation. New synthesis jobs are rejected until the cancelled call returns.
  A model call that never returns still requires a process restart and can
  prevent graceful worker shutdown.

```
wake -> LocalStt (whisper.cpp) -> HA conversation.process -> LocalTts (SanoTts) -> mpv
```

- Input is the AFE speech stream with automatic level control.
- ~16 MB anonymous memory between turns, ~85 MB peak during an STT
  decode; TTS adds ~13 MB while synthesizing. TTS takes about as long as
  the reply it speaks (RTF ~1.0 on 2 threads).
- Engines: `third_party/whisper.cpp/README.md`,
  `third_party/sanotts/README.md`, `third_party/espeak-ng/README.md`.

### HA setup: allow device actions

The `ha` backend uses the Assist pipeline protocol
(`VoiceAssistantRequest`), which needs no extra permission. The `local`
backend instead sends `conversation.process` as a
`HomeassistantActionRequest` and waits for the
`HomeassistantActionResponse`. HA only runs it when the ESPHome option
"Allow the device to perform Home Assistant actions" is enabled. This
option is off by default for newly added devices.

When the option is off, HA drops the request without replying. HA shows a
repair issue ("... is not permitted to perform Home Assistant actions"),
and the device logs:

```
conversation.process timed out (call_id=N); check that 'Allow the device
to perform Home Assistant actions' is enabled for this device in HA
```

To enable it:

1. Go to Settings -> Devices & services -> ESPHome.
2. Open this device and click Configure.
3. Check "Allow the device to perform Home Assistant actions".

HA reconnects to the device on its own. A working turn logs
`conversation reply (continue=N): '...'`.
