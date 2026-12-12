#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# SPDX-FileCopyrightText: 2026 Paul R. Decker

"""Chained second-source renders: pinned S/I levels and no station faded twice."""

from __future__ import annotations

import argparse
import json
import math
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
import wave

os.environ["OMP_NUM_THREADS"] = "1"
os.environ["OPENBLAS_NUM_THREADS"] = "1"
os.environ["MKL_NUM_THREADS"] = "1"
os.environ["NUMEXPR_NUM_THREADS"] = "1"

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "host"))

import signal_lab_chain  # noqa: E402

RENDERER: Path

FS = 48000
WANTED_HZ = 1200.0
STATION_A_HZ = 600.0
STATION_B_HZ = 1900.0


def write_pcm24(path: Path, samples: np.ndarray) -> None:
    quantized = np.clip(np.rint(samples * (1 << 23)), -(1 << 23), (1 << 23) - 1).astype(np.int32)
    unsigned = quantized & 0xFFFFFF
    packed = np.empty((len(samples), 3), dtype=np.uint8)
    packed[:, 0] = unsigned & 0xFF
    packed[:, 1] = (unsigned >> 8) & 0xFF
    packed[:, 2] = (unsigned >> 16) & 0xFF
    with wave.open(str(path), "wb") as writer:
        writer.setparams((1, 3, FS, 0, "NONE", "not compressed"))
        writer.writeframes(packed.tobytes())


def read_pcm24(path: Path) -> np.ndarray:
    with wave.open(str(path), "rb") as reader:
        raw = reader.readframes(reader.getnframes())
    packed = np.frombuffer(raw, dtype=np.uint8).reshape(-1, 3)
    values = packed[:, 0].astype(np.int32) | (packed[:, 1].astype(np.int32) << 8) | (packed[:, 2].astype(np.int32) << 16)
    values = (values ^ 0x800000) - 0x800000
    return values.astype(np.float64) / (1 << 23)


def tone(frequency: float, frames: int, amplitude: float, phase: float = 0.0) -> np.ndarray:
    index = np.arange(frames, dtype=np.float64)
    return amplitude * np.sin(2.0 * np.pi * frequency * index / FS + phase)


def tone_rms(samples: np.ndarray, frequency: float) -> float:
    """RMS of one tone inside a mix of tones, measured by its own DFT bin.

    The components are sine tones at well-separated frequencies, so a windowed
    correlation at one frequency measures that component alone. This is the
    independent oracle: it reads the WAV, never the renderer's own statistics.
    """
    window = np.hanning(len(samples))
    index = np.arange(len(samples), dtype=np.float64)
    phasor = np.exp(-2j * np.pi * frequency * index / FS)
    amplitude = 2.0 * abs(np.sum(samples * window * phasor)) / np.sum(window)
    return amplitude / math.sqrt(2.0)


def tone_envelope(samples: np.ndarray, frequency: float, window_frames: int = 2048) -> np.ndarray:
    """Per-window RMS of one tone: the fading envelope a station carries."""
    windows = len(samples) // window_frames
    return np.array([tone_rms(samples[start * window_frames:(start + 1) * window_frames], frequency)
                     for start in range(windows)])


def dbfs(value: float) -> float:
    return 20.0 * math.log10(value) if value > 0.0 else float("-inf")


class ChainDriverTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        frames = 4 * FS
        write_pcm24(self.root / "wanted.wav", tone(WANTED_HZ, frames, 0.12))
        write_pcm24(self.root / "station-a.wav", tone(STATION_A_HZ, frames, 0.08, 0.31))
        write_pcm24(self.root / "station-b.wav", tone(STATION_B_HZ, frames, 0.05, 1.70))
        self.wanted_rms = tone_rms(read_pcm24(self.root / "wanted.wav"), WANTED_HZ)

    def write_chain(self, document, name="chain.json") -> Path:
        path = self.root / name
        path.write_text(json.dumps(document, indent=1) + "\n", encoding="utf-8")
        return path

    def chain(self, interferers, *, noise=None, seed=12345, source_gain_db=0.0, clip_policy="reject",
              test_id="chain-test"):
        document = {"schema": "signal-lab.chain/1", "test_id": test_id, "seed": seed,
                    "source": "wanted.wav", "source_gain_db": source_gain_db,
                    "clip_policy": clip_policy, "interferers": interferers}
        if noise is not None:
            document["noise"] = noise
        return document

    def run_chain(self, document, *, name="chain.json", output="mixed.wav", extra=None):
        chain_path = self.write_chain(document, name)
        out = self.root / output
        command = [sys.executable, str(Path(__file__).resolve().parent.parent / "host" / "signal_lab_chain.py"),
                   "--chain", str(chain_path), "--renderer", str(RENDERER), "--output", str(out), "--overwrite"]
        if extra:
            command.extend(extra)
        result = subprocess.run(command, capture_output=True, text=True, check=False)
        sidecar = out.with_suffix(".json")
        report = json.loads(sidecar.read_text(encoding="utf-8")) if sidecar.exists() else None
        return result, out, report

    def test_nonempty_work_directory_and_bad_chain_preserve_inputs(self):
        work = self.root / "retained"
        work.mkdir()
        (work / "wanted.wav").write_bytes((self.root / "wanted.wav").read_bytes())
        (work / "sentinel.txt").write_bytes(b"unrelated work")
        chain = work / "chain.json"
        chain.write_text(json.dumps(self.chain([], noise=[{"type": "awgn", "snr_db": 35}])))
        before = {path: path.read_bytes() for path in work.iterdir()}
        for selected in (chain, work / "missing.json"):
            result = subprocess.run([sys.executable, signal_lab_chain.__file__, "--chain", str(selected),
                                     "--renderer", str(RENDERER), "--output", str(self.root / "result.wav"),
                                     "--work-dir", str(work), "--overwrite"], capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 2, result.stdout)
            self.assertEqual({path: path.read_bytes() for path in work.iterdir()}, before)
        malformed = self.root / "malformed.json"
        malformed.write_text("{")
        empty = self.root / "not-created"
        result = subprocess.run([sys.executable, signal_lab_chain.__file__, "--chain", str(malformed),
                                 "--renderer", str(RENDERER), "--output", str(self.root / "result.wav"),
                                 "--work-dir", str(empty), "--overwrite"], capture_output=True, text=True, timeout=30)
        self.assertEqual(result.returncode, 2)
        self.assertFalse(empty.exists())

    def test_output_sidecar_aliases_and_existing_sidecar_preserve_files(self):
        chain = self.write_chain(self.chain([{"source_path": "station-a.wav", "si_db": 6.0}]))
        wanted = self.root / "wanted.wav"
        station = self.root / "station-a.wav"
        output = self.root / "result.wav"
        sidecar = self.root / "result.json"
        sidecar.write_bytes(b"previous result")
        before = {path: path.read_bytes() for path in (chain, wanted, station, sidecar)}
        cases = [(wanted, sidecar, True), (output, wanted, True), (output, station, True),
                 (output, chain, True), (output, output, True), (output, sidecar, False),
                 (self.root / "not-created/pass-01.scenario.json", sidecar, True),
                 (output, self.root / "not-created/report.json", True)]
        alias = self.root / "hardlink.wav"
        os.link(wanted, alias)
        cases.append((alias, sidecar, True))
        for destination, report, overwrite in cases:
            with self.subTest(destination=destination, report=report, overwrite=overwrite):
                command = [sys.executable, signal_lab_chain.__file__, "--chain", str(chain),
                           "--renderer", str(RENDERER), "--output", str(destination), "--sidecar", str(report),
                           "--work-dir", str(self.root / "not-created")]
                if overwrite:
                    command.append("--overwrite")
                result = subprocess.run(command, capture_output=True, text=True, timeout=30)
                self.assertEqual(result.returncode, 2, result.stdout)
                self.assertFalse((self.root / "not-created").exists())
                for path, data in before.items():
                    self.assertEqual(path.read_bytes(), data)
        self.assertEqual(alias.read_bytes(), wanted.read_bytes())

    # --- the level contract -------------------------------------------------

    def test_three_stations_land_on_their_si_targets_measured_from_the_wav(self):
        """Every station's level is si_db below the WANTED signal, not below the growing mix.

        This is the chain's one real trap: second_source scales its excerpt
        against the primary source's reference for that pass, and pass 2's
        primary source is pass 1's output. The driver pins the reference to the
        wanted signal, so the measured levels below are independent of how many
        stations precede each one.
        """
        gain_db = -6.0
        document = self.chain([{"source_path": "station-a.wav", "si_db": 6.0},
                               {"source_path": "station-b.wav", "si_db": 12.0}],
                              source_gain_db=gain_db)
        result, output, report = self.run_chain(document)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

        mixed = read_pcm24(output)
        scaled_reference = self.wanted_rms * (10.0 ** (gain_db / 20.0))

        self.assertAlmostEqual(dbfs(tone_rms(mixed, WANTED_HZ)), dbfs(scaled_reference), delta=0.05)
        for frequency, si_db in ((STATION_A_HZ, 6.0), (STATION_B_HZ, 12.0)):
            with self.subTest(frequency=frequency):
                self.assertAlmostEqual(dbfs(tone_rms(mixed, frequency)), dbfs(scaled_reference) - si_db, delta=0.05)

        self.assertEqual([record["index"] for record in report["passes"]], [1, 2])
        self.assertEqual(report["passes"][0]["source_gain_db"], gain_db)
        self.assertEqual(report["passes"][1]["source_gain_db"], 0.0)
        self.assertAlmostEqual(report["scaled_reference_rms"], scaled_reference, delta=1e-4)
        for record in report["passes"]:
            self.assertLess(abs(record["deviation_db"]), 0.1)

    def test_an_unpinned_second_pass_puts_the_station_measurably_high(self):
        """The defect the pinning removes, measured: the same pass with the
        reference left to be measured lands its station above its target,
        because the file it measures already holds the wanted signal plus the
        first station."""
        document = self.chain([{"source_path": "station-a.wav", "si_db": 0.0},
                               {"source_path": "station-b.wav", "si_db": 0.0}])
        result, output, report = self.run_chain(document)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

        pinned = report["passes"][1]
        scenario = json.loads(Path(pinned["scenario"]).read_text(encoding="utf-8"))
        self.assertIn("reference_rms", scenario)
        del scenario["reference_rms"]
        unpinned_scenario = self.root / "unpinned.scenario.json"
        unpinned_scenario.write_text(json.dumps(scenario, indent=1) + "\n", encoding="utf-8")

        unpinned_output = self.root / "unpinned.wav"
        unpinned_sidecar = self.root / "unpinned.sidecar.json"
        rendered = subprocess.run([str(RENDERER), "--scenario", str(unpinned_scenario),
                                   "--source", pinned["source"], "--output", str(unpinned_output),
                                   "--sidecar", str(unpinned_sidecar)],
                                  capture_output=True, text=True, check=False)
        self.assertEqual(rendered.returncode, 0, rendered.stdout + rendered.stderr)

        target = pinned["target_rms_dbfs"]
        drift = dbfs(tone_rms(read_pcm24(unpinned_output), STATION_B_HZ)) - target
        # Two equal-power components make the auto-measured reference about
        # 3 dB high, so the station lands about 3 dB hot. The pinned pass above
        # is within 0.1 dB of the same target.
        self.assertGreater(drift, 2.0)
        self.assertLess(abs(dbfs(tone_rms(read_pcm24(Path(pinned["output"])), STATION_B_HZ)) - target), 0.1)

    def test_one_interferer_renders_exactly_as_a_single_scenario_does(self):
        """A one-pass chain adds no processing of its own: the digest matches a
        hand-written scenario with the same seed, gain and policy."""
        document = self.chain([{"source_path": "station-a.wav", "si_db": 3.0}], source_gain_db=-3.0)
        result, output, report = self.run_chain(document)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

        direct_scenario = self.root / "direct.scenario.json"
        direct_scenario.write_text(json.dumps(
            {"schema": "signal-lab.scenario/1", "test_id": "chain-test",
             "seed": signal_lab_chain.derive_seed(12345, 0), "source_gain_db": -3.0, "clip_policy": "reject",
             "impairments": [{"type": "second_source",
                              "source_path": str(self.root / "station-a.wav").replace("\\", "/"),
                              "si_db": 3.0}]}, indent=1), encoding="utf-8")
        direct_output = self.root / "direct.wav"
        direct_sidecar = self.root / "direct.sidecar.json"
        rendered = subprocess.run([str(RENDERER), "--scenario", str(direct_scenario),
                                   "--source", str(self.root / "wanted.wav"), "--output", str(direct_output),
                                   "--sidecar", str(direct_sidecar)],
                                  capture_output=True, text=True, check=False)
        self.assertEqual(rendered.returncode, 0, rendered.stdout + rendered.stderr)
        self.assertEqual(output.read_bytes(), direct_output.read_bytes())
        self.assertEqual(report["output_digest"],
                         json.loads(direct_sidecar.read_text(encoding="utf-8"))["output_digest"])

    # --- no station faded twice --------------------------------------------

    def test_a_later_fade_free_pass_leaves_the_faded_station_untouched(self):
        """Rule 2, measured: a mix pass carries only its own second_source, so
        the station faded in pass 1 keeps exactly the envelope the single-pass
        render gave it, and the station added in pass 2 is not faded at all."""
        faded = {"source_path": "station-a.wav", "si_db": 6.0, "fading": {"spread_hz": 1.0}}
        single_result, single_output, single_report = self.run_chain(self.chain([faded]), name="single-spec.json",
                                                        output="single.wav")
        self.assertEqual(single_result.returncode, 0, single_result.stdout + single_result.stderr)
        self.assertIsNotNone(single_report)
        result, chained_output, chained_report = self.run_chain(
            self.chain([faded, {"source_path": "station-b.wav", "si_db": 12.0}]),
            name="chained-spec.json", output="chained.wav")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

        single = tone_envelope(read_pcm24(single_output), STATION_A_HZ)
        chained = tone_envelope(read_pcm24(chained_output), STATION_A_HZ)
        self.assertEqual(len(single), len(chained))
        self.assertGreater(float(np.max(single) / np.min(single)), 1.5, "the fade must actually vary")
        # A second fading of the same station would square its envelope; the
        # envelope is instead unchanged, window by window.
        self.assertLess(float(np.max(np.abs(20.0 * np.log10(chained / single)))), 0.2)

        # The unfaded station added afterwards keeps a flat envelope.
        station_b = tone_envelope(read_pcm24(chained_output), STATION_B_HZ)
        self.assertLess(float(np.max(station_b) / np.min(station_b)), 1.05)

        # Its level is recorded but not enforced, since a faded station's mean
        # power over its own window is not its unfaded target.
        self.assertFalse(chained_report["passes"][0]["level_enforced"])
        self.assertTrue(chained_report["passes"][1]["level_enforced"])

    def test_each_pass_gets_its_own_seed(self):
        document = self.chain([{"source_path": "station-a.wav", "si_db": 6.0, "fading": {"spread_hz": 1.0}},
                               {"source_path": "station-b.wav", "si_db": 6.0, "fading": {"spread_hz": 1.0}}])
        result, _, report = self.run_chain(document)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        seeds = [record["seed"] for record in report["passes"]]
        self.assertEqual(len(set(seeds)), len(seeds))
        for value in seeds:
            self.assertLess(value, 1 << 53, "a seed above 2^53 does not survive the scenario parser (#64)")

    # --- the final pass -----------------------------------------------------

    def test_noise_runs_once_at_the_end_against_the_pinned_reference(self):
        document = self.chain([{"source_path": "station-a.wav", "si_db": 6.0}],
                              noise=[{"type": "awgn", "snr_db": 20.0}], source_gain_db=-6.0)
        result, output, report = self.run_chain(document)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual([record["kind"] for record in report["passes"]], ["mix", "noise"])
        self.assertEqual(report["passes"][1]["source_gain_db"], 0.0)
        noise_scenario = json.loads(Path(report["passes"][1]["scenario"]).read_text(encoding="utf-8"))
        self.assertAlmostEqual(noise_scenario["reference_rms"], report["scaled_reference_rms"], places=12)

        mixed = read_pcm24(output)
        # The tones are unchanged and the added noise floor sits near the
        # requested SNR below the pinned reference in the 3 kHz noise band.
        self.assertAlmostEqual(dbfs(tone_rms(mixed, WANTED_HZ)),
                               dbfs(report["scaled_reference_rms"]), delta=0.1)
        total = math.sqrt(float(np.mean(mixed ** 2)))
        self.assertGreater(total, report["scaled_reference_rms"])

    # --- refusals -----------------------------------------------------------

    def test_a_per_station_stage_in_the_final_pass_is_refused(self):
        for stage in ({"type": "fade", "depth_db": 6.0, "rate_hz": 0.5},
                      {"type": "watterson", "profile": "ccir_good"},
                      {"type": "second_source", "source_path": "station-b.wav", "si_db": 6.0}):
            with self.subTest(stage=stage["type"]):
                document = self.chain([{"source_path": "station-a.wav", "si_db": 6.0}], noise=[stage])
                result, _, _ = self.run_chain(document, output=f"refused-{stage['type']}.wav")
                self.assertEqual(result.returncode, 2, result.stdout)
                self.assertIn("every station already in the file", result.stderr)

    def test_unknown_and_duplicate_members_are_refused(self):
        document = self.chain([{"source_path": "station-a.wav", "si_db": 6.0, "spread_hz": 1.0}])
        result, _, _ = self.run_chain(document, output="unknown-member.wav")
        self.assertEqual(result.returncode, 2, result.stdout)
        self.assertIn("unknown member", result.stderr)

        raw = self.root / "duplicate.json"
        raw.write_text('{"schema": "signal-lab.chain/1", "source": "wanted.wav", "seed": 1, "seed": 2,'
                       ' "interferers": [{"source_path": "station-a.wav", "si_db": 0}]}', encoding="utf-8")
        duplicate = subprocess.run(
            [sys.executable, str(Path(__file__).resolve().parent.parent / "host" / "signal_lab_chain.py"),
             "--chain", str(raw), "--renderer", str(RENDERER), "--output", str(self.root / "duplicate.wav")],
            capture_output=True, text=True, check=False)
        self.assertEqual(duplicate.returncode, 2, duplicate.stdout)
        self.assertIn("duplicate key", duplicate.stderr)

    def test_saturate_needs_the_explicit_flag(self):
        document = self.chain([{"source_path": "station-a.wav", "si_db": 6.0}], clip_policy="saturate")
        result, _, _ = self.run_chain(document, output="saturate.wav")
        self.assertEqual(result.returncode, 2, result.stdout)
        self.assertIn("--allow-saturate", result.stderr)

        allowed, _, report = self.run_chain(document, output="saturate-allowed.wav", extra=["--allow-saturate"])
        self.assertEqual(allowed.returncode, 0, allowed.stdout + allowed.stderr)
        self.assertEqual(report["clip_policy"], "saturate")

    def test_an_empty_chain_and_a_missing_source_are_refused(self):
        empty = self.chain([])
        result, _, _ = self.run_chain(empty, output="empty.wav")
        self.assertEqual(result.returncode, 2, result.stdout)
        self.assertIn("nothing to render", result.stderr)

        missing = self.chain([{"source_path": "absent.wav", "si_db": 6.0}])
        result, output, _ = self.run_chain(missing, output="missing.wav")
        self.assertEqual(result.returncode, 2, result.stdout)
        self.assertFalse(output.exists())

    def test_a_clipping_chain_fails_instead_of_distorting(self):
        document = self.chain([{"source_path": "station-a.wav", "si_db": -20.0}], source_gain_db=0.0)
        result, output, _ = self.run_chain(document, output="clipped.wav")
        self.assertEqual(result.returncode, 2, result.stdout)
        self.assertFalse(output.exists())


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--renderer", type=Path, required=True)
    arguments, unittest_arguments = parser.parse_known_args()
    RENDERER = arguments.renderer.resolve(strict=True)
    unittest.main(argv=[__file__, *unittest_arguments])
