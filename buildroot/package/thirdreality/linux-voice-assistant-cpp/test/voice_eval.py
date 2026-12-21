"""Pack and score offline voice_bench inputs. See doc/voice-eval.md."""

import argparse
import math
import re
import statistics
import sys
import wave
from collections import defaultdict
from pathlib import Path

RATE = 16000
NUMBERS = dict(zip("5 10 30 50 70".split(), "five ten thirty fifty seventy".split()))


def words(text):
    return [NUMBERS.get(w, w) for w in re.findall("[a-z0-9]+", text.lower())]


def distance(reference, hypothesis):
    row = list(range(len(hypothesis) + 1))
    for a in reference:
        new = [row[0] + 1]
        for i, b in enumerate(hypothesis):
            new.append(min(new[-1] + 1, row[i + 1] + 1, row[i] + (a != b)))
        row = new
    return row[-1]


def table(path):
    records = {}
    for row in path.read_text().splitlines():
        key, *fields = row.split("\t")
        if not key or any(c.isspace() for c in key) or key in records or len(fields) != 3:
            raise ValueError(f"{path}: invalid or duplicate record {key!r}")
        records[key] = fields
    if not records:
        raise ValueError(f"{path}: no records")
    return records


def pack(manifest):
    for key, (_, path, _) in table(manifest).items():
        with wave.open(str(manifest.parent / path), "rb") as wav:
            if wav.getparams()[:3] != (1, 2, RATE) or not 0 < wav.getnframes() <= RATE * 13:
                raise ValueError(f"{key}: expected mono S16 16 kHz, at most 13 s")
            n = wav.getnframes()
            pcm = wav.readframes(n)
            if len(pcm) != n * 2:
                raise ValueError(f"{key}: short file")
            sys.stdout.buffer.write(f"{key} {n}\n".encode() + pcm)


def score(manifest, results, vad):
    expected, actual = table(manifest), table(results)
    if expected.keys() != actual.keys():
        raise ValueError(f"unmatched IDs: {expected.keys() ^ actual.keys()}")
    groups = defaultdict(list)
    for key, (group, _, text) in expected.items():
        cpu, wall, output = actual[key]
        if vad:
            if output not in ("0", "1"):
                raise ValueError(f"{key}: expected VAD decision")
            reference, hypothesis = [bool(text.strip())], [output == "1"]
        else:
            reference, hypothesis = words(text), words(output)
        groups[group].append((distance(reference, hypothesis), len(reference), float(cpu), float(wall)))
    for group, rows in groups.items():
        errors, counts, cpu, wall = zip(*rows)
        p95 = sorted(wall)[math.ceil(0.95 * len(rows)) - 1]
        wer = f"{sum(errors) / sum(counts):.2%}" if sum(counts) and not vad else "-"
        print(f"{group}: exact={errors.count(0)}/{len(rows)} errors={sum(errors)} wer={wer} "
              f"cpu_mean_s={statistics.mean(cpu):.6f} wall_p95_s={p95:.6f}")


def cue(dry, mixed, processed):
    import numpy as np

    def samples(path, channels):
        return np.fromfile(path, dtype="<i2").reshape(-1, channels).astype(float)

    target = samples(dry, 4)[:, :2]
    before, after = samples(mixed, 4)[:, :2], samples(processed, 2)
    if not len(target) or target.shape != before.shape or target.shape != after.shape:
        raise ValueError("expected equal non-empty sample counts")
    for i in range(2):
        def rms(signal):
            return math.sqrt(np.mean(signal[:, i] ** 2))

        error_in, error_out = rms(before - target), rms(after - target)
        if not error_in:
            raise ValueError("missing echo in input")
        reduction = 20 * math.log10(error_in / error_out) if error_out else math.inf
        label = "error_reduction" if rms(target) else "erle"
        print(f"mic{i + 1}: in_rms={error_in:.3f} out_rms={error_out:.3f} {label}_db={reduction:.2f}")


def align(speech, tx, rx, onset):
    # Require sample identity through the beginning of the command.
    sent, received = tx.read_bytes(), rx.read_bytes()
    length = min(2 * RATE * 2, len(sent), len(received))
    prefix = sent[:length]
    source = speech.read_bytes()
    pos = source.find(prefix)
    if (length < RATE * 2 or length % 2 or pos < 0 or pos % 2 or
            source.find(prefix, pos + 1) >= 0 or prefix != received[:length]):
        raise ValueError("no unique bit-exact match for the first 1–2 seconds")
    offset = onset - pos // 2
    if not 0 <= offset < length // 2:
        raise ValueError("command onset outside the matched prefix")
    print(f"matched_samples={length // 2} command_lead_ms={offset * 1000 / RATE:.2f}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    for name, fields in (("pack", ["manifest"]), ("score", ["manifest", "results"]),
                         ("cue", ["dry", "mixed", "processed"]), ("align", ["speech", "tx", "rx"])):
        sub = commands.add_parser(name)
        for field in fields:
            sub.add_argument(field, type=Path)
        if name == "score":
            sub.add_argument("--vad", action="store_true")
        if name == "align":
            sub.add_argument("onset", type=int, help="command start sample in speech.pcm")
    args = vars(parser.parse_args())
    action = args.pop("command")
    {"pack": pack, "score": score, "cue": cue, "align": align}[action](**args)


if __name__ == "__main__":
    main()
