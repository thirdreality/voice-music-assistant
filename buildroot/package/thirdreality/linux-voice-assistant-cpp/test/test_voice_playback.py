"""Offline playback alignment tests. No microphone or speaker required."""

from contextlib import redirect_stdout
import io
from pathlib import Path
import tempfile
import unittest
import wave

import numpy as np

import voice_playback as vp


class PlaybackTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        self.manifest = root / "manifest.tsv"
        self.capture = root / "capture.raw"
        self.speech = root / "speech.pcm"
        self.output = root / "stimuli.wav"
        self.manifest.write_text("a\ttest\ta.wav\tone\nb\ttest\tb.wav\ttwo\n")
        rng = np.random.default_rng(1234)
        for key, size in (("a", 3223), ("b", 4800)):
            with wave.open(str(root / (key + ".wav")), "wb") as wav:
                wav.setparams((1, 2, vp.RATE, 0, "NONE", ""))
                wav.writeframes(rng.integers(-900, 900, size).astype("<i2").tobytes())

    def record(self, drift=0):
        vp.prepare(self.manifest, self.output)
        with wave.open(str(self.output)) as wav:
            signal = np.frombuffer(wav.readframes(wav.getnframes()), "<i2")
        self.assertEqual(len(signal) % vp.FRAME, 0)
        self.assertFalse(signal[:vp.RATE].any())
        self.assertFalse(signal[-vp.RATE:].any())
        # Two microphones with different values, playback offset by an
        # unaligned number of samples, optional dropout in the middle.
        self.lag = vp.RATE + 371
        raw = np.zeros((len(signal) + 2 * vp.RATE, 4), "<i2")
        raw[:, 0] = np.arange(len(raw))
        raw[:, 1] = -raw[:, 0]
        cut = vp.RATE + 5000
        raw[self.lag:self.lag + cut, 2] = signal[:cut] // 8
        raw[self.lag + cut + drift:self.lag + len(signal) + drift, 2] = signal[cut:] // 8
        raw[:, 3] = raw[:, 2]
        raw.tofile(self.capture)
        raw[:, 0].tofile(self.speech)
        return raw

    def test_mics_and_alignment(self):
        raw = self.record()
        near = self.capture.with_suffix(".near")
        vp.near(self.capture, near)
        data = vp.four_channels(near)
        np.testing.assert_array_equal(data[:, :2], raw[:, :2])
        self.assertFalse(data[:, 2:].any())
        np.testing.assert_array_equal(vp.four_channels(self.capture), raw)
        bench = io.BytesIO()
        vp.extract(self.manifest, self.capture, self.speech, 1000, bench)
        bench.seek(0)
        for key, offset, size in (("a", vp.RATE, 3223), ("b", 2 * vp.RATE + 3360, 4800)):
            n = vp.LEAD + size + vp.TAIL
            self.assertEqual(bench.readline(), f"{key} {n}\n".encode())
            start = self.lag + offset - vp.LEAD + vp.AFE_DELAY
            self.assertEqual(bench.read(n * 2), raw[start:start + n, 0].tobytes())
        self.assertEqual(bench.read(), b"")

    def test_direct_matches_stimulus_and_extracted_duration(self):
        vp.prepare(self.manifest, self.output)
        with wave.open(str(self.output)) as wav:
            signal = np.frombuffer(wav.readframes(wav.getnframes()), "<i2")
        out = io.BytesIO()
        vp.direct(self.manifest, out)
        out.seek(0)
        for key, offset, size in (("a", vp.RATE, 3223), ("b", 2 * vp.RATE + 3360, 4800)):
            n = vp.LEAD + size + vp.TAIL
            self.assertEqual(out.readline(), f"{key} {n}\n".encode())
            data = np.frombuffer(out.read(n * 2), "<i2")
            self.assertFalse(data[:vp.LEAD].any())
            self.assertFalse(data[-vp.TAIL:].any())
            np.testing.assert_array_equal(data[vp.LEAD:-vp.TAIL], signal[offset:offset + size])
        self.assertEqual(out.read(), b"")

    def test_stimulus_rejects_silence_or_wrong_channel_count(self):
        for channels, reason in ((1, "silence"), (2, "mono")):
            with wave.open(str(self.manifest.parent / "a.wav"), "wb") as wav:
                wav.setparams((channels, 2, vp.RATE, 0, "NONE", ""))
                wav.writeframes(bytes(channels * 2 * vp.RATE))
            with self.assertRaisesRegex(ValueError, reason):
                vp.prepare(self.manifest, self.output)
            self.assertFalse(self.output.exists())

    def test_no_partial_results_on_drift(self):
        self.record(drift=vp.FRAME)
        bench = io.BytesIO()
        with self.assertRaisesRegex(ValueError, "b: DAC alignment failed"):
            vp.extract(self.manifest, self.capture, self.speech, 1000, bench)
        self.assertEqual(bench.getvalue(), b"")

    def test_invalid_recording(self):
        raw = self.record()
        raw[:, 2:] = 0
        raw.tofile(self.capture)
        with self.assertRaisesRegex(ValueError, "alignment failed"):
            vp.extract(self.manifest, self.capture, self.speech, 1000, io.BytesIO())
        self.speech.write_bytes(b"")
        with self.assertRaisesRegex(ValueError, "AFE output"):
            vp.extract(self.manifest, self.capture, self.speech, 1000, io.BytesIO())
        self.capture.write_bytes(bytes(8 * vp.FRAME - 1))
        with self.assertRaisesRegex(ValueError, "complete"):
            vp.four_channels(self.capture)

    def test_pair_preserves_timing_and_channel_order(self):
        speech = np.arange(8001, dtype="<i2")
        mic = np.roll(speech, -vp.AFE_DELAY)
        speech.tofile(self.speech)
        mic.tofile(self.capture)
        out = io.BytesIO()
        vp.pair("test1", self.speech, self.capture, 140, out)
        out.seek(0)
        self.assertEqual(out.readline(), b"test1 140 8001\n")
        data = np.frombuffer(out.read(), "<i2").reshape(-1, 2)
        np.testing.assert_array_equal(data[:, 0], speech)
        np.testing.assert_array_equal(data[:, 1], mic)

    def test_pair_rejects_mismatches_before_writing(self):
        out = io.BytesIO()
        self.speech.write_bytes(b"\0" * 1600)
        self.capture.write_bytes(b"\0" * 1598)
        with self.assertRaisesRegex(ValueError, "matching"):
            vp.pair("test", self.speech, self.capture, 400, out)
        for key, ms in (("test bad", 400), ("test", -1), ("test", 401)):
            with self.assertRaisesRegex(ValueError, "pre-roll"):
                vp.pair(key, self.speech, self.speech, ms, out)
        self.assertEqual(out.getvalue(), b"")

    def test_bad_manifest_and_existing_files(self):
        self.manifest.write_text("a\ttest\ta.wav\tone\na\ttest\tb.wav\ttwo\n")
        with self.assertRaisesRegex(ValueError, "duplicate"):
            vp.prepare(self.manifest, self.output)
        self.assertFalse(self.output.exists())
        self.output.write_bytes(b"keep")
        with self.assertRaises(FileExistsError):
            vp.prepare(self.manifest, self.output)
        self.assertEqual(self.output.read_bytes(), b"keep")

    def test_compare_counts_missing_speech_and_checks_ids(self):
        before = self.manifest.with_suffix(".before")
        after = self.manifest.with_suffix(".after")
        before.write_text("a\t1\t1\tOne.\nb\t1\t1\t\n")
        after.write_text("b\t1\t1\tTwo!\na\t1\t1\t1\n")
        output = io.StringIO()
        with redirect_stdout(output):
            vp.compare(self.manifest, before, after)
        self.assertEqual(output.getvalue().count("exact=1/2 first=1/2 errors=1/2 wer=50.00%"), 2)
        self.assertIn("gained=1 lost=1", output.getvalue())
        after.write_text("a\t1\t1\tone\n")
        with self.assertRaisesRegex(ValueError, "manifest IDs"):
            vp.compare(self.manifest, before, after)

    def test_echo_requires_silence_even_for_matching_playback(self):
        before = self.manifest.with_suffix(".before")
        after = self.manifest.with_suffix(".after")
        before.write_text("a\t1\t1\tOne.\nb\t1\t1\t\n")
        after.write_text("b\t1\t1\tTwo!\na\t1\t1\t \n")
        output = io.StringIO()
        with redirect_stdout(output):
            vp.compare(self.manifest, before, after, echo=True)
        self.assertEqual(output.getvalue(), "before nonempty=1/2\nafter nonempty=1/2\n"
                                            "removed=1 introduced=1\n")


if __name__ == "__main__":
    unittest.main()
