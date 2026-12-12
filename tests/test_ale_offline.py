#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# SPDX-FileCopyrightText: 2026 Paul R. Decker
"""Exercise generated ALE through the exported WAV and channel-tool boundaries."""
import argparse
import json
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest
import wave

ALE: Path
RENDERER: Path


class AleOfflineTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.source = self.root / "sounding.wav"
        self.invoke(ALE, "generate", self.source, "ABC")

    def invoke(self, *args, code=0):
        result = subprocess.run([str(arg) for arg in args], capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, code, result.stdout + result.stderr)
        return result

    def test_generated_sounding_and_wrong_address(self):
        with wave.open(str(self.source), "rb") as reader:
            self.assertEqual((reader.getframerate(), reader.getnchannels(), reader.getsampwidth()), (48000, 1, 3))
            self.assertGreater(reader.getnframes(), 0)
            self.assertEqual(len(reader.readframes(reader.getnframes())), reader.getnframes() * 3)
        self.invoke(ALE, "check", self.source, "ABC")
        self.invoke(ALE, "check", self.source, "XYZ", code=1)

    def test_identity_and_seeded_noise_recover_expected_words(self):
        for name, document in (("identity", {"impairments": []}),
                               ("noise", {"seed": 12345, "source_gain_db": -12,
                                          "clip_policy": "reject", "impairments": [{"type": "awgn", "snr_db": 35}]})):
            with self.subTest(name=name):
                scenario = self.root / (name + ".json")
                scenario.write_text(json.dumps(document), encoding="utf-8")
                output = self.root / (name + ".wav")
                self.invoke(RENDERER, "--source", self.source, "--scenario", scenario,
                            "--output", output, "--sidecar", self.root / (name + "-result.json"))
                self.invoke(ALE, "check", output, "ABC")

    def test_expected_word_followed_by_another_word_fails(self):
        other = self.root / "other.wav"
        self.invoke(ALE, "generate", other, "XYZ")
        joined = self.root / "joined.wav"
        with wave.open(str(joined), "wb") as writer:
            writer.setparams((1, 3, 48000, 0, "NONE", "not compressed"))
            for path in (self.source, other):
                with wave.open(str(path), "rb") as reader:
                    writer.writeframes(reader.readframes(reader.getnframes()))
        self.invoke(ALE, "check", joined, "ABC", code=1)

    def test_invalid_rate_truncation_silence_and_missing_input_fail(self):
        data = bytearray(self.source.read_bytes())
        data[24:28] = struct.pack("<I", 44100)
        bad = self.root / "bad-rate.wav"
        bad.write_bytes(data)
        self.invoke(ALE, "check", bad, "ABC", code=1)
        bad = self.root / "truncated.wav"
        bad.write_bytes(self.source.read_bytes()[:-31])
        self.invoke(ALE, "check", bad, "ABC", code=1)
        silent = self.root / "silent.wav"
        with wave.open(str(silent), "wb") as writer:
            writer.setparams((1, 3, 48000, 0, "NONE", "not compressed"))
            writer.writeframes(bytes(48000 * 3))
        self.invoke(ALE, "check", silent, "ABC", code=1)
        self.invoke(ALE, "check", self.root / "missing.wav", "ABC", code=1)

    def test_refuses_overwrite_and_invalid_arguments(self):
        before = self.source.read_bytes()
        self.invoke(ALE, "generate", self.source, "ABC", code=1)
        self.assertEqual(self.source.read_bytes(), before)
        for command, address in (("invalid", "ABC"), ("generate", "aBC"), ("generate", "ABCD")):
            self.invoke(ALE, command, self.root / "absent.wav", address, code=2)
            self.assertFalse((self.root / "absent.wav").exists())


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--ale", type=Path, required=True)
    parser.add_argument("--renderer", type=Path, required=True)
    args, remaining = parser.parse_known_args()
    ALE, RENDERER = args.ale.resolve(), args.renderer.resolve()
    unittest.main(argv=[__file__, *remaining])
