"""Exercise a running speaker with the official wyoming==1.11.0 client.

Run from the allowed HA host. No external audio is played.
python3 wyoming_services.py SPEAKER_IP --wav command.wav --expect time
For a short command, add --check-pause to repeat it after 1.15 seconds of silence.
This sends both copies directly to Wyoming. HA may end a stream during the pause.
Optional sustained concurrent requests: --tts-count 1000 --stt-count 499
"""

import argparse
import asyncio
import struct
import wave
from pathlib import Path

from wyoming.asr import Transcribe, Transcript
from wyoming.audio import AudioChunk, AudioStart, AudioStop
from wyoming.client import AsyncTcpClient
from wyoming.error import Error
from wyoming.info import Describe, Info
from wyoming.tts import Synthesize, SynthesizeChunk, SynthesizeStart, SynthesizeStop


async def receive(client):
    event = await client.read_event()
    assert event is not None, "unexpected EOF"
    if Error.is_type(event.type):
        raise RuntimeError(Error.from_event(event).text)
    return event


async def describe(client):
    async with client:
        await client.write_event(Describe().event())
        return Info.from_event(await receive(client))


async def synthesize(client, streaming, text="Hello."):
    async with client:
        if streaming:
            await client.write_event(SynthesizeStart().event())
            await client.write_event(SynthesizeChunk(text[:3]).event())
            await client.write_event(SynthesizeChunk(text[3:]).event())
            # Audio must start before HA flushes the complete text.
        else:
            await client.write_event(Synthesize(text).event())
        start = AudioStart.from_event(await receive(client))
        assert (start.rate, start.width, start.channels) == (22050, 2, 1)
        audio = bytearray()
        chunk_sizes = []
        while True:
            event = await receive(client)
            if AudioStop.is_type(event.type):
                break
            assert AudioChunk.is_type(event.type)
            # Wait for actual PCM before sending the fallback full-text event.
            if streaming and not audio:
                await client.write_event(Synthesize(text).event())
                await client.write_event(SynthesizeStop().event())
            pcm = AudioChunk.from_event(event).audio
            assert pcm and len(pcm) % 2 == 0
            chunk_sizes.append(len(pcm))
            audio.extend(pcm)
        if streaming:
            assert (await receive(client)).type == "synthesize-stopped"
        assert len(audio) > 4000 and any(audio)
        if len(audio) > 22050 * 2:
            assert chunk_sizes[0] < max(chunk_sizes), "expected a short initial block"
        return audio


async def transcribe(client, pcm):
    async with client:
        await client.write_event(Transcribe(language="en").event())
        await client.write_event(AudioStart(16000, 2, 1).event())
        for offset in range(0, len(pcm), 640):
            await client.write_event(AudioChunk(16000, 2, 1, pcm[offset:offset + 640]).event())
        await client.write_event(AudioStop().event())
        return Transcript.from_event(await receive(client)).text


async def main(args):
    def client(port):
        return AsyncTcpClient(args.host, port, read_timeout=90)

    tts = await describe(client(args.tts_port))
    stt = await describe(client(args.stt_port))
    assert tts.tts[0].voices[0].name == "amy" and tts.tts[0].supports_synthesize_streaming
    assert stt.asr[0].requires_external_vad and "en" in stt.asr[0].models[0].languages
    assert tts.satellite is None and stt.satellite is None
    print("PASS discovery metadata")
    phrase = "The light in the living room has been turned off."
    plain = await synthesize(client(args.tts_port), False, phrase)
    streamed = await synthesize(client(args.tts_port), True, phrase)
    assert len(plain) == len(streamed), "stream replayed the final full-text event"
    print("PASS synthesis and streaming", len(plain), "bytes")
    # A constant tone and a single impulse both pass an absolute peak gate.
    tone = struct.pack("<hh", 1200, -1200) * 8000
    click = bytes(16000) + struct.pack("<h", -32768) + bytes(15998)
    # Soft edges may extend confirmed speech but may never trigger it.
    faint = bytes(8000) + struct.pack("<hh", 6, -6) * 4000 + bytes(8000)
    for noise in (bytes(32000), tone, click, faint):
        assert not await transcribe(client(args.stt_port), noise)
    async with client(args.stt_port) as conn:
        await conn.write_event(Transcribe().event())
        await conn.write_event(AudioStart(44100, 2, 2).event())
        assert Error.is_type((await conn.read_event()).type)
    print("PASS silence, steady tone, click and unsupported audio")

    async def repeat_tts():
        if not args.tts_count:
            return
        for _ in range(args.tts_count):
            await synthesize(client(args.tts_port), False, "Up")
        print(f"PASS {args.tts_count} additional syntheses")

    async def repeat_stt(pcm):
        for _ in range(args.stt_count + 1):
            text = await transcribe(client(args.stt_port), pcm)
            assert text and args.expect.lower() in text.lower()
        print(f"PASS {args.stt_count + 1} speech recognitions")

    if args.wav:
        with wave.open(str(args.wav)) as src:
            assert (src.getframerate(), src.getsampwidth(), src.getnchannels()) == (16000, 2, 1)
            pcm = src.readframes(src.getnframes())
        await asyncio.gather(repeat_stt(pcm), repeat_tts())
        if args.check_pause:
            # Both copies belong to one request. Joining them before decoding
            # can cause the second one to disappear as a supposed model loop.
            pair = pcm + bytes(1150 * 32) + pcm
            assert len(pair) <= 13 * 32000, "choose a shorter command"
            text = await transcribe(client(args.stt_port), pair)
            assert text.lower().count(args.expect.lower()) == 2, text
            print("PASS both commands across a long pause")
    elif args.tts_count:
        await repeat_tts()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("host")
    parser.add_argument("--stt-port", default=10301, type=int)
    parser.add_argument("--tts-port", default=10201, type=int)
    parser.add_argument("--wav", type=Path)
    parser.add_argument("--expect", default="")
    parser.add_argument("--check-pause", action="store_true",
                        help="use a short WAV containing --expect exactly once")
    parser.add_argument("--tts-count", type=int, default=0, help="additional short synthesis requests")
    parser.add_argument("--stt-count", type=int, default=0, help="additional transcriptions of --wav")
    options = parser.parse_args()
    if options.check_pause and not (options.wav and options.expect):
        parser.error("--check-pause requires --wav and --expect")
    if options.stt_count and not options.wav:
        parser.error("--stt-count requires --wav")
    asyncio.run(main(options))
