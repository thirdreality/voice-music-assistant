"""Prepare and align offline loudspeaker tests using a voice_eval manifest."""

import argparse
from contextlib import contextmanager
from pathlib import Path
import re
import sys
import wave

import numpy as np

from voice_eval import RATE, distance, table

FRAME = RATE // 100
AFE_DELAY = 544  # 20 ms spatial processing, 8 ms AEC, 6 ms NS
LEAD, TAIL = RATE // 5, 7 * RATE // 10


def stimuli(manifest):
    offset = RATE
    for key, (_, path, _) in table(manifest).items():
        with wave.open(str(manifest.parent / path), "rb") as wav:
            count = wav.getnframes()
            if (wav.getparams()[:3] != (1, 2, RATE) or
                    not FRAME <= count <= 13 * RATE - LEAD - TAIL):
                raise ValueError(f"{key}: expected mono S16 16 kHz, 10 ms to 12.1 s")
            data = np.frombuffer(wav.readframes(count), "<i2").astype(float)
        if len(data) != count:
            raise ValueError(f"{key}: incomplete WAV")
        frames = data[:count // FRAME * FRAME].reshape(-1, FRAME)
        rms = np.percentile(np.sqrt(np.mean(frames ** 2, axis=1)), 90)
        if not rms:
            raise ValueError(f"{key}: trim silence before preparing the test")
        clip = np.rint(data * min(4240 / rms, 23500 / np.max(np.abs(data)))).astype("<i2")
        pad = RATE + (-count) % FRAME
        yield key, offset, clip, pad
        offset += count + pad


@contextmanager
def new_output(path):
    # Never truncate a recording. Allow a retry after invalid input or
    # interrupted preparation without leaving a partial fixture behind.
    with path.open("xb") as file:
        try:
            yield file
        except BaseException:
            path.unlink(missing_ok=True)
            raise


def prepare(manifest, output):
    with new_output(output) as file, wave.open(file, "wb") as wav:
        wav.setparams((1, 2, RATE, 0, "NONE", ""))
        wav.writeframesraw(bytes(2 * RATE))
        for _, _, clip, pad in stimuli(manifest):
            wav.writeframesraw(clip.tobytes())
            wav.writeframesraw(bytes(2 * pad))


def direct(manifest, output):
    """Send the exact loudspeaker stimuli to STT with silent capture margins."""
    for key, _, clip, _ in stimuli(manifest):
        output.write(f"{key} {LEAD + len(clip) + TAIL}\n".encode())
        output.write(bytes(2 * LEAD))
        output.write(clip.tobytes())
        output.write(bytes(2 * TAIL))


def locate(reference, clip, expected):
    # Search only complete windows. The valid lags of the FFT correlation
    # cannot wrap around either endpoint.
    left = max(0, expected - RATE // 2)
    region = reference[left:expected + len(clip) + RATE // 2].astype(float)
    if len(region) < len(clip):
        raise ValueError("capture ends before test audio")
    size = 1 << (len(region) - 1).bit_length()
    product = np.fft.rfft(region, size) * np.conj(np.fft.rfft(clip, size))
    corr = np.fft.irfft(product, size)[:len(region) - len(clip) + 1]
    peak = int(np.argmax(corr))
    scale = np.linalg.norm(region[peak:peak + len(clip)]) * np.linalg.norm(clip)
    return left + peak, float(corr[peak] / scale) if scale else 0.


def four_channels(path):
    if not path.stat().st_size or path.stat().st_size % (8 * FRAME):
        raise ValueError("capture must contain complete four-channel 10 ms frames")
    return np.memmap(path, dtype="<i2", mode="r").reshape(-1, 4)


def near(capture, output):
    # The fixture was played on the device under test. Remove only the DAC
    # reference from a copy to model near-end speech. Keep both mics as-is.
    raw = four_channels(capture)
    with new_output(output) as file:
        for start in range(0, len(raw), RATE):
            samples = raw[start:start + RATE].copy()
            samples[:, 2:] = 0
            file.write(samples.tobytes())


def extract(manifest, capture, speech, start_ms, output):
    if start_ms < 0:
        raise ValueError("playback must start after capture begins")
    raw = four_channels(capture)
    if speech.stat().st_size != 2 * len(raw):
        raise ValueError("expected one AFE output sample per input frame sample")
    mono = np.memmap(speech, dtype="<i2", mode="r")
    lag = start_ms * RATE // 1000
    initial = None
    records = []
    for key, offset, clip, _ in stimuli(manifest):
        at, corr = locate(raw[:, 2], clip, offset + lag)
        lag = at - offset
        if initial is None:
            initial = lag
        if corr < .8 or abs(lag - initial) >= FRAME:
            raise ValueError(f"{key}: DAC alignment failed, correlation={corr:.3f} lag={lag}")
        begin = at - LEAD + AFE_DELAY
        end = at + len(clip) + TAIL + AFE_DELAY
        if begin < 0 or end > len(mono):
            raise ValueError(f"{key}: incomplete speech margins")
        records.append((key, begin, end))
        print(f"{key} lag={lag} correlation={corr:.3f}", file=sys.stderr)
    # A failed alignment invalidates the whole batch. Do not emit a subset.
    for key, begin, end in records:
        output.write(f"{key} {end - begin}\n".encode())
        output.write(mono[begin:end].tobytes())


def pair(key, speech, mic, pre_roll_ms, output):
    """Pack one complete local upload and its simultaneous raw mic channel."""
    if not key or any(c.isspace() for c in key) or not 0 <= pre_roll_ms <= 400:
        raise ValueError("expected a single ID and 0 to 400 ms of pre-roll")
    size = speech.stat().st_size
    if not 0 < size <= 2 * RATE * 13 or size % 2 or size != mic.stat().st_size:
        raise ValueError("expected matching mono S16 speech and mic channels up to 13 seconds")
    stereo = np.column_stack([np.fromfile(path, dtype="<i2") for path in (speech, mic)])
    if len(stereo) != size // 2:
        raise ValueError("incomplete paired recording")
    output.write(f"{key} {pre_roll_ms} {len(stereo)}\n".encode())
    output.write(stereo.astype("<i2", copy=False).tobytes())


def compare(manifest, before, after, *, echo=False):
    """Score the same IDs twice, with no number or spelling substitutions."""
    expected, baseline, candidate = map(table, (manifest, before, after))
    if not expected.keys() == baseline.keys() == candidate.keys():
        raise ValueError("both results must contain exactly the manifest IDs")

    if echo:
        # With the original render reference, the entire stimulus is echo.
        # Each transcript is an error, even if it matches the loudspeaker.
        def leaks(rows):
            return {key for key, row in rows.items() if row[2].strip()}

        a, b = leaks(baseline), leaks(candidate)
        print(f"before nonempty={len(a)}/{len(expected)}")
        print(f"after nonempty={len(b)}/{len(expected)}")
        print(f"removed={len(a - b)} introduced={len(b - a)}")
        return

    def words(row):
        return re.findall("[a-z0-9]+", row[2].lower())

    total = gained = lost = 0
    exact, first, errors = [0, 0], [0, 0], [0, 0]
    for key, row in expected.items():
        ref = words(row)
        if not ref:
            raise ValueError(f"{key}: English reference required")
        total += len(ref)
        a, b = words(baseline[key]), words(candidate[key])
        gained += a != ref and b == ref
        lost += a == ref and b != ref
        for i, hyp in enumerate((a, b)):
            exact[i] += hyp == ref
            first[i] += hyp[:1] == ref[:1]
            errors[i] += distance(ref, hyp)
    for i, label in enumerate(("before", "after")):
        print(f"{label} exact={exact[i]}/{len(expected)} first={first[i]}/{len(expected)} "
              f"errors={errors[i]}/{total} wer={errors[i] / total:.2%}")
    print(f"gained={gained} lost={lost}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    wav = commands.add_parser("prepare")
    wav.add_argument("manifest", type=Path)
    wav.add_argument("output", type=Path)
    dry = commands.add_parser("direct", help="pack the source without the room or AFE")
    dry.add_argument("manifest", type=Path)
    mic = commands.add_parser("near")
    mic.add_argument("capture", type=Path)
    mic.add_argument("output", type=Path)
    align = commands.add_parser("extract")
    align.add_argument("manifest", type=Path)
    align.add_argument("capture", type=Path)
    align.add_argument("speech", type=Path)
    align.add_argument("--start-ms", type=int, default=1000,
                       help="approximate start of playback relative to recording")
    paired = commands.add_parser("pair", help="pack a matched local upload for stt-paired")
    paired.add_argument("key")
    paired.add_argument("speech", type=Path)
    paired.add_argument("mic", type=Path)
    paired.add_argument("--pre-roll-ms", type=int, required=True)
    scores = commands.add_parser("compare")
    scores.add_argument("manifest", type=Path)
    scores.add_argument("before", type=Path)
    scores.add_argument("after", type=Path)
    scores.add_argument("--echo", action="store_true",
                        help="score echo-only recordings with no near-end speech")
    args = parser.parse_args()
    if args.command == "prepare":
        prepare(args.manifest, args.output)
    elif args.command == "direct":
        direct(args.manifest, sys.stdout.buffer)
    elif args.command == "near":
        near(args.capture, args.output)
    elif args.command == "pair":
        pair(args.key, args.speech, args.mic, args.pre_roll_ms, sys.stdout.buffer)
    elif args.command == "compare":
        compare(args.manifest, args.before, args.after, echo=args.echo)
    else:
        extract(args.manifest, args.capture, args.speech, args.start_ms, sys.stdout.buffer)
