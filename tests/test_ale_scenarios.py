#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# SPDX-FileCopyrightText: 2026 Paul R. Decker

"""ALE scenario fixtures: every file renders, repeats exactly, and sets its SNR reference explicitly.

The fixtures live in ``fixtures/scenarios/ale`` and are described in
``docs/modules/signal-lab-ale-scenarios.md``. The source here is a synthetic gated tone, mostly
silence like an ALE timeline, so the tests need no modem package and no recording.
"""

from __future__ import annotations

import argparse
import json
import math
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
FIXTURES = ROOT / "fixtures" / "scenarios" / "ale"
RENDERER: Path

SAMPLE_RATE = 48_000
FRAME_COUNT = 96_000
BURST_FRAMES = 4_800            # 0.1 s of tone ...
BURST_PERIOD_BLOCKS = 4         # ... then three blocks of silence: a 25 percent duty cycle
BURST_PEAK = 0.1
BURST_RMS = BURST_PEAK / math.sqrt(2.0)
PCM24_SCALE = 1 << 23
PCM24_BYTES = 3
GAP_WINDOW = slice(12_000, 19_000)   # inside the silence that follows the first burst

EXPECTED_STAGES = {
    "watterson-good": ["watterson", "awgn"],
    "watterson-moderate": ["watterson", "awgn"],
    "watterson-poor": ["watterson", "awgn"],
    "weak-under-strong": ["second_source", "awgn"],
    "cw-carrier": ["cw", "awgn"],
    "rtty-neighbour": ["cw", "awgn"],
    "impulse-noise": ["impulse", "awgn"],
    "offset-minus-16-hz": ["frequency_shift", "awgn"],
    "retime-challenger-delayed-path": ["watterson", "awgn"],
    "retime-challenger-clock-step": ["awgn", "sample_slip"],
    "retime-challenger-echo": ["second_source", "awgn"],
}
CLOCK_STEP_FRAMES_DELETED = 12


def write_gated_source(path: Path) -> None:
    """Write a deterministic PCM24 tone that is on for one block in every four."""
    data = bytearray()
    for frame in range(FRAME_COUNT):
        active = (frame // BURST_FRAMES) % BURST_PERIOD_BLOCKS == 1
        value = round(BURST_PEAK * math.sin(2.0 * math.pi * 1000.0 * frame / SAMPLE_RATE) * PCM24_SCALE) if active else 0
        data.extend(struct.pack("<i", value)[:PCM24_BYTES])
    fmt = struct.pack("<HHIIHH", 1, 1, SAMPLE_RATE, SAMPLE_RATE * PCM24_BYTES, PCM24_BYTES, 24)
    body = b"WAVEfmt " + struct.pack("<I", len(fmt)) + fmt + b"data" + struct.pack("<I", len(data)) + data
    path.write_bytes(b"RIFF" + struct.pack("<I", len(body)) + body)


def read_samples(path: Path) -> list[float]:
    raw = path.read_bytes()
    start = raw.index(b"data") + 8
    return [int.from_bytes(raw[offset:offset + PCM24_BYTES], "little", signed=True) / PCM24_SCALE
            for offset in range(start, len(raw) - PCM24_BYTES + 1, PCM24_BYTES)]


def rms(values: list[float]) -> float:
    return math.sqrt(sum(value * value for value in values) / len(values))


class AleScenarioTests(unittest.TestCase):
    def setUp(self) -> None:
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.source = self.root / "wanted.wav"
        write_gated_source(self.source)
        shutil.copy(self.source, self.root / "interferer.wav")

    def render(self, scenario: Path, stem: str) -> tuple[Path, dict]:
        """Render beside the source so a scenario's relative interferer path resolves."""
        local = self.root / f"{stem}.scenario.json"
        shutil.copy(scenario, local)
        output = self.root / f"{stem}.wav"
        sidecar = self.root / f"{stem}.json"
        result = subprocess.run([str(RENDERER), "--scenario", str(local), "--source", str(self.source),
                                 "--output", str(output), "--sidecar", str(sidecar)],
                                cwd=self.root, capture_output=True, text=True, check=False)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(result.stderr, "")
        return output, json.loads(sidecar.read_text(encoding="utf-8"))

    def test_the_fixture_set_is_the_documented_one(self) -> None:
        self.assertEqual(sorted(path.stem for path in FIXTURES.glob("*.json")), sorted(EXPECTED_STAGES))

    def test_every_scenario_names_its_stages_and_pins_its_reference(self) -> None:
        test_ids = set()
        for stem, stages in EXPECTED_STAGES.items():
            with self.subTest(scenario=stem):
                document = json.loads((FIXTURES / f"{stem}.json").read_text(encoding="utf-8"))
                self.assertEqual(document["schema"], "signal-lab.scenario/1")
                self.assertEqual([stage["type"] for stage in document["impairments"]], stages)
                self.assertEqual(document["clip_policy"], "reject")
                # An ALE timeline is mostly silence, so "auto" would dilute the reference.
                self.assertNotIn("reference", document)
                self.assertGreater(document["reference_rms"], 0.0)
                self.assertTrue(document["test_id"].startswith("ALE-"), document["test_id"])
                test_ids.add(document["test_id"])
        self.assertEqual(len(test_ids), len(EXPECTED_STAGES))

    def test_every_scenario_renders_and_repeats_byte_for_byte(self) -> None:
        for stem in EXPECTED_STAGES:
            with self.subTest(scenario=stem):
                first, _ = self.render(FIXTURES / f"{stem}.json", f"{stem}-a")
                second, _ = self.render(FIXTURES / f"{stem}.json", f"{stem}-b")
                self.assertEqual(first.read_bytes(), second.read_bytes())

    def test_only_the_clock_step_changes_the_length(self) -> None:
        for stem in EXPECTED_STAGES:
            with self.subTest(scenario=stem):
                output, _ = self.render(FIXTURES / f"{stem}.json", stem)
                deleted = CLOCK_STEP_FRAMES_DELETED if stem == "retime-challenger-clock-step" else 0
                self.assertEqual(len(read_samples(output)), FRAME_COUNT - deleted)

    def test_an_explicit_reference_delivers_the_labelled_snr_and_auto_does_not(self) -> None:
        """Gap 3 of the ALE plan: "auto" averages over the silence between frames."""
        label_snr_db = 20.0
        gain_db = -12.0
        expected_noise_rms = BURST_RMS * 10.0 ** (gain_db / 20.0) * 10.0 ** (-label_snr_db / 20.0)
        results = {}
        for name, reference in (("explicit", {"reference_rms": BURST_RMS}), ("auto", {"reference": "auto"})):
            scenario = {"schema": "signal-lab.scenario/1", "seed": 5, "source_gain_db": gain_db, "clip_policy": "reject",
                        **reference, "impairments": [{"type": "awgn", "snr_db": label_snr_db}]}
            path = self.root / f"{name}-source.json"
            path.write_text(json.dumps(scenario), encoding="utf-8")
            output, _ = self.render(path, name)
            results[name] = 20.0 * math.log10(rms(read_samples(output)[GAP_WINDOW]) / expected_noise_rms)
        # The noise band's equivalent bandwidth leaves a small fixed offset; the pass bound is 1 dB.
        self.assertAlmostEqual(results["explicit"], 0.0, delta=1.0, msg=results)
        # "auto" measures the first to the last non-zero sample, so the noise lands well below the label.
        self.assertLess(results["auto"], -4.0, msg=results)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--renderer", type=Path, required=True)
    arguments, unittest_arguments = parser.parse_known_args()
    RENDERER = arguments.renderer.resolve(strict=True)
    unittest.main(argv=[__file__, *unittest_arguments])
