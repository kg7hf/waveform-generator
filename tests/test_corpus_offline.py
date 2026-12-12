#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# SPDX-FileCopyrightText: 2026 Paul R. Decker
"""Exercise the exported transmitter, channel renderer and decoder together."""
import argparse
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class OfflineCorpusTests(unittest.TestCase):
    def test_generated_payloads_survive_both_profiles_and_cache_is_reused(self):
        with tempfile.TemporaryDirectory(prefix="wfg-corpus-") as directory:
            output = Path(directory) / "corpus"
            base = [sys.executable, "-B", str(ROOT / "host/corpus.py"),
                    "--spec", str(ROOT / "corpus/public-smoke.json"), "--root", str(output),
                    "--tx", str(ARGS.tx), "--decoder", str(ARGS.decoder),
                    "--engines", "siso,adaptive", "--jobs", "1"]
            def run(stage):
                process = subprocess.run(base + ["--stage", stage], cwd=ROOT, capture_output=True, text=True, timeout=300)
                self.assertEqual(process.returncode, 0, process.stdout + process.stderr)
            run("all")
            summary = json.loads((output / "manifests/summary.json").read_text())
            self.assertEqual(summary["files"], 6)
            self.assertEqual(set(summary["counts"]["by_mode"]), {"600L", "1200S"})
            for engine in ("siso", "adaptive"):
                self.assertEqual(summary["engines"][engine]["rows"], 6)
                self.assertEqual(summary["engines"][engine]["complete"], 6)
                rows = json.loads((output / ("manifests/scores-%s.json" % engine)).read_text())["rows"]
                for row in rows:
                    self.assertEqual(row["status"], "measured")
                    self.assertTrue(row["mode_ok"] and row["eom_detected"])
                    self.assertEqual((row["bit_errors"], row["missing_bytes"], row["extra_bytes"]), (0, 0, 0))
            before = {p: (p.stat().st_mtime_ns, p.read_bytes()) for p in output.rglob("*.decode.log")}
            self.assertEqual(len(before), 12)
            run("score")
            self.assertEqual(before, {p: (p.stat().st_mtime_ns, p.read_bytes()) for p in before})
            run("summary")
            run("verify")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tx", type=lambda p: Path(p).resolve(strict=True), required=True)
    parser.add_argument("--decoder", type=lambda p: Path(p).resolve(strict=True), required=True)
    ARGS = parser.parse_args()
    unittest.main(argv=[sys.argv[0]], verbosity=2)
