# Third-party notices: linux-voice-assistant-cpp

The LVA sources in this package are Apache-2.0 (repo root `LICENSE`).
The binaries also contain or ship the components below. Because
espeak-ng and the sanoTTS runtime are GPL-3.0-or-later and are linked
into `liblva_speech.so`, that library and the `linux-voice-assistant-cpp`
binary that links it are distributed under GPL-3.0-or-later as a whole.
The complete corresponding source is this repository; the firmware can
be rebuilt and installed with `./go` (see the repo root `README.md`).

Installed on the device as
`/usr/share/thirdreality/licenses/linux-voice-assistant-cpp/`.

## Linked into liblva_speech.so / the LVA binary

| Component | Version | Licence | Licence text |
|---|---|---|---|
| eSpeak-NG (TTS phonemizer) | `csukuangfj/espeak-ng@ed530aa113046142eb5115cf2fc9157854d0ffe1` | GPL-3.0-or-later | `third_party/espeak-ng/COPYING` |
| sanoTTS piperlite runtime | `Ampixa/sanoTTS@f73b8382bc98a1c8de3488ba30d727ab82587828` (modified, see `third_party/sanotts/README.md`) | GPL-3.0-or-later | `third_party/sanotts/LICENSE` |
| whisper.cpp + ggml (STT) | `0c7be696371069e0baa2515ed7aa08d5a5473aa6` + `lva-whisper-memory.patch` | MIT | `third_party/whisper.cpp/LICENSE` |
| TFLite Micro microfrontend (wake-word features) | via `OHF-Voice/pymicro-features` v2.0.2 | Apache-2.0 | `third_party/microfrontend/LICENSE` |
| kissfft, (c) 2003-2010 Mark Borgerding | via `OHF-Voice/pymicro-features` v2.0.2 | BSD-3-Clause | `third_party/microfrontend/LICENSE.kissfft` |
| ESPHome native API `.proto` | aioesphomeapi v46.34.0 | MIT | See below |
| sendspin-cpp (Sendspin player, static) | `Sendspin/sendspin-cpp` v0.10.0 | Apache-2.0 | `LICENSE` in the sendspin-cpp package |
| micro-flac, micro-opus, micro-ogg-demuxer (via sendspin-cpp) | pinned in `sendspin-cpp.mk` | Apache-2.0 | sendspin-cpp package `third_party/` |
| Opus codec (via micro-opus) | `xiph/opus@22244de` | BSD-3-Clause | sendspin-cpp package `third_party/micro-opus/lib/opus/COPYING` |
| IXWebSocket (via sendspin-cpp) | `machinezone/IXWebSocket@64fae76` | BSD-3-Clause | sendspin-cpp package `third_party/ixwebsocket/LICENSE.txt` |
| noise-c (via sendspin-cpp) | `esphome-libs/noise-c@a1e0880` | MIT | sendspin-cpp package `third_party/noise-c/COPYING` |
| ArduinoJson (header-only, via sendspin-cpp) | `bblanchon/ArduinoJson@3252013` | MIT | sendspin-cpp package `third_party/arduinojson/LICENSE.txt` |

## Shipped alongside

| Component | Licence | Notes |
|---|---|---|
| `libtensorflowlite_c.so` (TensorFlow Lite C API) | Apache-2.0 | `third_party/tflite_c/README.md` |
| espeak-ng data (`/usr/share/thirdreality/tts/espeak-ng-data`) | GPL-3.0-or-later | English subset |
| TTS voice "amy" (`/usr/share/thirdreality/tts/amy`) | GPL-3.0 (sanoTTS weights) | Distilled from piper `en_US-amy-medium` (rhasspy/piper-voices) |
| Whisper tiny.en model (downloaded to `/data/models/stt`) | MIT | `huggingface.co/ggerganov/whisper.cpp` |
| microWakeWord models (`wakewords/microwakeword`) | Apache-2.0 | `esphome/micro-wake-word-models` |
| openWakeWord models (`wakewords/openwakeword`) | CC-BY-NC-SA-4.0 | `dscripka/openWakeWord` pretrained models; only used with `--wakeword-type open` |
| UI sounds (`/usr/share/thirdreality/sounds`) | CC-BY-4.0 | Home Assistant Voice PE sounds, (c) 2024 Clayton Charles Tapp |

Licence texts installed next to this file: `GPL-3.0.txt`,
`MIT-whisper.cpp.txt`, `Apache-2.0.txt`, `BSD-3-Clause-kissfft.txt`.

## aioesphomeapi

MIT License

Copyright (c) 2018 Otto Winter

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
