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
- [Wyoming speech services](#wyoming-speech-services) let Home
  Assistant use the speaker for English STT and TTS independently
- MicroWakeWord and OpenWakeWord (TFLite C runtime, dlopen)
- Automatic microphone gain and peak limiting for wake words and speech.
  STT Speech Boost adds 0–12 dB (default 0) to detected speech on the
  processed channel outside playback. Wake detection and the raw microphone
  channel are unchanged. Select device processing to use this adjustment.
  [Auto dual-mic processing](#microphone-processing) with WebRTC noise
  suppression and ALSA echo cancellation using hardware loopback.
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

On first discovery, HA leaves **Thinking Sound** disabled. The thinking
tone defaults to off. Enable its switch on the device page to change it.
**Wake Sound** remains available by default. [Sendspin](#sendspin) starts
automatically on new devices and uses the existing media player.

To adjust individual wake and stop sensitivities, noise suppression, speech
boost, conversation delay or local speech rate, open the device's disabled
entities and enable the settings you need.

| Entity | object_id |
|---|---|
| Media Player | `linux_voice_assistant_media_player` |
| Mute (microphone input) | `mute` |
| Wake Sound | `wake_sound` |
| Wake Word Sensitivity | `wake_word_sensitivity` |
| Thinking Sound | `thinking_sound` |
| Wake Word 1 / 2 Sensitivity | `wake_word_1_sensitivity`, `wake_word_2_sensitivity` |
| Stop Word Sensitivity | `stop_word_sensitivity` |
| Continue Conversation Delay | `continue_conversation_delay` |
| Mic Noise Suppression | `mic_noise` |
| STT Speech Boost (dB) | `speech_boost_db` |
| Speech Rate (Local TTS) | `speech_rate` |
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
values by slot. Stop detection has a separate sensitivity setting. For playback,
TTS and verification, see [command-line cutoffs](#wake-and-stop-cutoffs-command-line-only).

### HA speech gain and diagnostics

The speaker controls microphone gain locally. By default it asks Home
Assistant to use a 1.0 multiplier. Wake detection, local recognition and
speaker volume are independent of this multiplier.

For custom firmware, `--ha-audio-multiplier` accepts a fixed factor or
`auto`. Automatic mode estimates a factor for each listening request and
respects `--ha-auto-gain-limit`. It uses 1.0 for steady noise, insufficient
speech or an active **STT Speech Boost**. During playback both modes use
1.0. The factor stays fixed for the turn, so higher values can clip loud speech.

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

Explicit firmware checks, installs and requested media playback may still
access the internet. Enabling background access starts or resumes an
incomplete [Whisper download](#whisper-model-at-startup) automatically.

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
For ordinary Assist, streaming starts before the wake chime and includes
up to 400 ms of audio before detection. The startup option `--wake-pre-roll-ms`
adjusts this interval for ordinary commands. Longer intervals can include
the wake word in the transcript. Verified wakes use a separate interval.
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
--enable-sendspin          Start Sendspin even if previously disabled in HA
--disable-sendspin         Disable Sendspin for this process
--host <addr>              Bind address (default: 0.0.0.0)
--preferences-file <p>     Prefs file (default: /data/conf/sound.json)
--audio-device <dev>       PulseAudio device (default: system default)
--wakeword-type <type>     "micro" or "open" (default: micro)
--wakeword-models <ids>    Comma-separated model IDs (default: okay_nabu)
--wake-cutoff <key=value>  Wake or stop threshold, repeatable (default: automatic)
--wake-pre-roll-ms <ms>    HA audio before detection, 0-2000 (default: 400)
--ha-audio-multiplier <n|auto>  HA input gain, 0.5-2.0 (default 1.0)
--ha-auto-gain-limit <n>        Automatic gain ceiling, 1.0-2.0 (default 1.5)
--capture-backend <b>      Capture backend: alsa|pulse (default: alsa)
--capture-alsa-device <d>  ALSA capture device (default: hw:0,4)
--capture-afe <mode>       auto|legacy|delay-sum|mvdr (default: auto on dual-mic ALSA)
--afe-config <path>        Dual-mic calibration JSON, including linear_wake
--capture-mic-channel <n>  0-based mic channel in ALSA stream (default: 0)
--capture-ref-channels <c> Comma-separated 0-based ref channels for AEC;
                           empty or "none" disables AEC (default: 2,3)
--continue-conversation-delay <s>
                           Seconds to wait after TTS finishes before opening
                           the mic for a continued conversation (default: 0.5)
--voice-backend <b>        ha|local (default: ha). ha = stream audio to the HA
                           Assist pipeline; local = on-device STT + TTS.
                           A saved voice_backend overrides this default.
--disable-wyoming          Disable both Wyoming services and their discovery
--wyoming-stt              Share only Whisper STT if used alone
--wyoming-tts              Share only Amy TTS if used alone
--wyoming-stt-port <port>  STT TCP port (10301)
--wyoming-tts-port <port>  TTS TCP port (10201)
--wyoming-bind <IPv4>      Local listen address (0.0.0.0, dual stack if available)
--wyoming-allow-host <IP>  Restrict remote access to this IPv4 address
--wyoming-idle-unload <s>  Release unused shared engines after 1-86400 s (120)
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

### Microphone processing

On the standard four-channel ALSA input the speaker defaults to
`--capture-afe auto`. Auto uses microphones 0 and 1, with channels 2 and 3
as the playback reference for acoustic echo cancellation (AEC). No startup
script edits or HA settings are needed.

For microWakeWord, Auto runs the main detector and a second detector fed by
the linear AEC output. The second path needs a playback reference and a
warmed-up echo canceller. It covers wake words only. Stop and OpenWakeWord
continue to use the main path. The two detectors share the selected wake
words and use the existing sensitivity settings.

| Desired behavior | Arguments to add to the existing launch command |
|---|---|
| Auto with both wake paths | None |
| Auto with only the main wake path | `--afe-config /data/conf/afe.json` with `{"linear_wake": false}` in the file |
| Single-microphone WebRTC processing | `--capture-afe legacy` (omit `--afe-config`) |
| Auto without a playback reference | `--capture-ref-channels none` (disables AEC and the linear path) |

If you already use calibration JSON, change only the `linear_wake` field.
An explicit boolean overrides the mode default. A missing field keeps the
default. The `delay-sum` and `mvdr` modes use one wake path unless you set
`"linear_wake": true`. Legacy keeps its own linear detector with ALSA AEC.

PulseAudio and older ALSA layouts that use channels 2 or 3 for the mic or
0 or 1 for playback reference default to Legacy. Explicit dual-mic modes
require the standard ALSA layout. Restart the voice service after changing
startup arguments. Check `capture backend` in the startup log for the
selected AFE, AEC and linear wake settings.

### Wake and stop cutoffs (command line only)

For everyday use, leave these options out and select **Wake Word Sensitivity**
in Home Assistant. The speaker uses the active slots' normal thresholds and
calibrates the linear detector automatically. The 14 overrides below have no
HA entities. The speaker ignores old cutoff keys in `/data/conf/sound.json`
and never saves startup overrides there.

To tune a custom firmware build, add one `--wake-cutoff key=value` per override
to the existing launch command in
[`S99ha-speaker`](../tr-proj-ha-speaker/script/S99ha-speaker). For example,
to change slot 1 during music and the stop word during announcements, use
the following command inside the script, keeping its file descriptor and
background handling. The numbers are examples.

```sh
/usr/bin/linux-voice-assistant-cpp \
    --name "$spk_name" \
    --wake-cutoff playback_wake_word_1_cutoff=0.61 \
    --wake-cutoff tts_stop_word_cutoff=0.91 \
    --port 6053 7>&- &
```

On a running device with a writable startup script, edit the same command
in `/etc/init.d/S99ha-speaker`, then run the following. Avoid starting a
second instance while the service is running.

```sh
/usr/bin/linux-voice-assistant-cpp --help
/etc/init.d/S99ha-speaker voice-assistant restart
```

Use a decimal value from 0 to 1. Higher positive values require a stronger
match. Lower positive values increase sensitivity and can cause false wakes.
A value of 1 can prevent detection. Omit a key or set it to `0` to restore
automatic selection for that key. The last occurrence of each key wins.
Invalid names and out-of-range values prevent startup. To undo all changes,
remove the added arguments and restart the service.

Slots 1 and 2 follow the selected wake words in order, including after a
model change. An empty slot has no effect. Stop has its own threshold.

| When the override applies | Wake slot 1 | Wake slot 2 | Stop |
|---|---|---|---|
| Music and Sendspin | `playback_wake_word_1_cutoff` | `playback_wake_word_2_cutoff` | `playback_stop_word_cutoff` |
| Foreground TTS and announcements | `tts_wake_word_1_cutoff` | `tts_wake_word_2_cutoff` | `tts_stop_word_cutoff` |
| Linear AEC during music | `linear_playback_wake_word_1_cutoff` | `linear_playback_wake_word_2_cutoff` | `linear_playback_stop_word_cutoff` |
| Linear AEC during TTS and announcements | `linear_tts_wake_word_1_cutoff` | `linear_tts_wake_word_2_cutoff` | `linear_tts_stop_word_cutoff` |
| HA wake verification while idle | `verified_wake_word_1_cutoff` | `verified_wake_word_2_cutoff` | — |

Foreground announcements take priority over ducked music. For each detector,
the first nonzero override below wins. If none applies, the speaker uses
the normal sensitivity on the primary path and its calibrated threshold on
the linear path.

| Detector | Music | Speech and announcements |
|---|---|---|
| Primary | Playback | TTS → Playback |
| Linear AEC | Linear Playback → Playback | Linear TTS → TTS → Linear Playback → Playback |

Linear overrides only affect an active microWakeWord linear AEC detector.
The Auto mode enables the linear wake path by default with a playback
reference. The linear stop detector is available only on the legacy WebRTC
path. See [microphone processing](#microphone-processing) for mode selection.

Verified overrides apply to the primary detector when HA requests wake
audio for a fresh turn without playback. They do not enable verification.
Leave them automatic for wake words unsupported by the HA pipeline.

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
src/wyoming/                Wyoming TCP protocol, service discovery and speech providers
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

Sendspin starts automatically on new devices. Music Assistant can discover
the speaker without enabling anything in Home Assistant. Use **Media Player**
for playback. There is no separate Sendspin switch in HA. Automations that
used the former switch to control playback should target the media player.

### Sendspin startup options

| Startup arguments | Behavior |
|---|---|
| Neither flag | Start Sendspin unless the former HA switch was saved as off. |
| `--enable-sendspin` | Start Sendspin even if the former switch was off. |
| `--disable-sendspin` | Skip the client, its timer, retries and discovery announcements. Other media sources remain available. |

Both flags take no value. If both occur, the last one wins. They apply to
the current process and leave the old `sendspin_enabled` value in
`/data/conf/sound.json` unchanged. Removing the flags and restarting restores
the saved choice, or the default when there is no saved choice.

To keep Sendspin disabled across restarts, add `--disable-sendspin` to the
existing launch command in [`S99ha-speaker`](../tr-proj-ha-speaker/script/S99ha-speaker).
For a device that previously had Sendspin turned off, use `--enable-sendspin`
in the same place to turn it back on. Keep the other startup arguments.

```sh
/usr/bin/linux-voice-assistant-cpp \
    --name "$spk_name" \
    --disable-sendspin \
    --port 6053 7>&- &
```

After updating the script on the speaker, restart the voice service with
`/etc/init.d/S99ha-speaker voice-assistant restart`. This interrupts active
playback and voice sessions. The speaker keeps its Music Assistant identity
and pairing data when Sendspin is disabled.

### Playback and discovery

- The HA media player state follows the active source. A Sendspin stream
  reads PLAYING from stream start to stream end.
- PAUSE / PLAY go to the whole Sendspin group. STOP leaves the group
  (this speaker only). `play_media sendspin://current` resumes the group;
  `sendspin://host:port` connects to that server.
- mpv and Sendspin take the speaker from each other. Voice turns and HA
  announcements duck Sendspin (-20 dB).
- Volume and mute are synced both ways with the server.
- Tap: abort TTS, else pause / resume. Double tap: music LED on/off
  (`led_disabled` in `/data/conf/sendspin.json`, off by default).
- The speaker publishes `_sendspin._tcp` (port 8928, TXT `path=/sendspin`)
  once the client starts. If startup fails, it retries every five seconds.
- Identity and pairing live in `/data/conf/sendspin-state/`; keep it to
  keep the Music Assistant player. The client sends the device MAC, so
  Music Assistant hides the duplicate HA media player.
- Requires Music Assistant 2.10.7+ or 2.11.0b4+ (Sendspin 1.0.0-rc1).

## Wyoming speech services

The speaker can provide English speech recognition and synthesis to Assist.
The existing ESPHome integration still handles the microphone, wake words,
playback and satellite controls. Both services start by default. Sharing
is controlled by [startup options](#wyoming-startup-options).

1. Connect the speaker through the ESPHome integration. Allow background
   internet access for the first Whisper download.
2. Open **Settings → Devices & services** and add the discovered **3R Speaker
   XXXX Amy** and **3R Speaker XXXX Whisper** Wyoming services. The suffix
   identifies the speaker. For manual setup, add **Wyoming Protocol** once
   per service with the speaker address and the port below.
3. In **Settings → Voice assistants**, edit an English assistant. Choose
   either or both services and any compatible conversation agent.
4. Assign that assistant to this speaker to use the pipeline for its own
   commands. Sharing alone leaves the current assistant and routing unchanged.
   For a device using the [local voice backend](#local-voice-backend), switch
   to HA routing first.

| Service | Default TCP port | Format |
|---|---:|---|
| Amy (SanoTTS) | 10201 | English text to 22,050 Hz mono S16LE, including streaming input |
| Whisper (tiny.en) | 10301 | 16,000 Hz mono S16LE to English text, up to 30 seconds per request |

Amy ships with the firmware. Whisper appears after the model is installed.
The speaker can download it before HA connects. See
[Whisper model at startup](#whisper-model-at-startup).

Use the Amy entity with Home Assistant's `tts.speak` action to play on any
compatible media player. A synthesis request by itself never plays audio on
the speaker. When sharing TTS, announcements with a media URL play that
audio directly to avoid synthesizing the same announcement twice.

**Privacy and access.** Wyoming uses plain TCP. Use a trusted network and
keep these ports off the public internet. By default the only remote client
allowed is the active ESPHome voice client. Connect Home Assistant to the
speaker first, or pin an IPv4 address with `--wyoming-allow-host`. Loopback
clients on the speaker are also allowed. Sharing never exposes a live
microphone feed. With the default Assist pipeline, microphone audio goes
to HA even if HA sends it back to this speaker for transcription. With
the local voice backend, only the text of local commands goes to HA.

### Whisper model at startup

After loading preferences, LVA checks the size of
`/data/models/stt/ggml-tiny.en-q5_1.bin` before starting audio capture.
If the file is missing or has the wrong size, LVA starts a background
download when **Allow Background Internet Access** is on. This applies
even with `--disable-wyoming` or TTS-only sharing. A custom `--stt-model`
path is managed by the operator and is never downloaded automatically.

LVA checks that the remaining model download leaves at least 120 MiB
free on `/data` for OTA updates. It rechecks during transfer and stops
if space runs low. LVA resumes from the `.part` file and verifies SHA-256 before installing
the download. The first five attempts are spaced by 5, 10, 20 and 40 seconds.
If the last attempt fails due to a temporary network error, the next batch
starts after 15 minutes. Turning background access off pauses the transfer.
Turning it on again allows a new attempt immediately.

### Wyoming startup options

Edit the existing LVA command in `/etc/init.d/S99ha-speaker`. To disable
Wyoming listeners and discovery, change the last line of that command to

```sh
    --port 6053 --disable-wyoming 7>&- &
```

Keep any custom ESPHome port. Apply the change when the speaker is idle.

```sh
/etc/init.d/S99ha-speaker voice-assistant restart
```

`--disable-wyoming` takes precedence over the service flags. Local voice
processing remains independent. With no flags or with both service flags,
both services are enabled. Use `--wyoming-stt` or `--wyoming-tts` alone
to share a single engine. Keep the two ports distinct from each other and
the ESPHome API port. Use `--wyoming-bind 127.0.0.1` for loopback only.

For example, these options share only TTS with a Home Assistant instance
at 192.168.1.20.

```sh
--wyoming-tts --wyoming-allow-host 192.168.1.20 --wyoming-tts-port 10201
```

Discovery and idle connections do not load the models. In HA mode the
first recognition or synthesis request loads the corresponding engine.
After 120 seconds without a job the speaker unloads the shared models.
Adjust the timeout with `--wyoming-idle-unload` in seconds.

The speaker processes one inference job at a time. A local voice turn can
interrupt shared work. A busy client should retry later. Idle model release
applies only when the local voice backend does not need the models.

## Local voice backend

The default `--voice-backend ha` sends voice commands and spoken answers to
HA-initiated questions to the Assist pipeline. Choose STT and TTS providers
in Home Assistant, including the speaker's shared Wyoming services.

For on-device processing, use `--voice-backend local`. The speaker performs
STT and TTS and sends only text to HA for intent handling. This mode does
not accept HA-initiated spoken answers. Voice sharing works independently.

A saved `voice_backend` in `/data/conf/sound.json` takes precedence over
the startup option. Upgrades keep existing `local` and `ha` settings. The
former hybrid mode maps to `ha`. To move an older local device to Assist,
stop the voice service, set only `voice_backend` to `"ha"` in the JSON file
and start the service again. Remove the key to follow the startup option.

- Amy and its phonemizer data ship in `/usr/share/thirdreality/tts`.
  Local speech and shared STT use the same Whisper model in `/data/models/stt`.
  Its initial download requires background internet access. Downloads resume
  after a drop and the speaker verifies SHA-256 before installation.
- While a local model is missing, wake input waits for the model. The speaker
  keeps local routing even if the download fails. Once the model is installed,
  the voice service restarts when idle to activate local speech.
- "Speech Rate (Local TTS)" (100-250 wpm, 165 = normal speed) applies
  to new local and shared Amy requests without a restart. Home Assistant
  selects the voice in its Assist pipeline.
- The shared inference thread handles TTS initialization, speed changes
  and synthesis. The `lva-tts` worker writes local replies to WAV files.
  The main loop polls completed jobs and starts playback.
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
